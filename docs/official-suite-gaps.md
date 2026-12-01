# Official Lua 5.4 suite — measured gaps

Gate: `make official` (`tests/official_suite.py`), which builds `wf` from `src/`
against the same nine files the library ships and diffs every file against the
real `lua54ref.exe` (Lua 5.4.8, PUC-Rio).

Suite: `lua-5.4.8-tests` from <https://www.lua.org/tests/> — 33 files.

Conditions for the numbers below: Windows 11, gcc 16.1.0 (MinGW/UCRT),
`-O1`, `wf` linked with `-Wl,--stack,33554432`, 60 s per file, cwd = the suite
directory, measured 2026-11-29.

## Score

```
parity: 4/27 files pass under both (6 excluded: the reference fails them too)
```

The six excluded files (`all.lua`, `attrib.lua`, `big.lua`, `files.lua`,
`main.lua`, plus one more) need PUC's private C test library `T` or the real
`lua` binary's option parsing; they fail under the reference here too, so they
say nothing about Wua.

## Where each file first diverges

| file | first divergence | class |
|---|---|---|
| bitwise.lua | `attempt to 'band' a string with a string` | string metatable `__band` dispatch on binary ops |
| calls.lua | `calls.lua:140` | tail-call semantics |
| closure.lua | TIMEOUT | infinite loop, upvalue/_ENV area |
| constructs.lua | `constructs.lua:166` | operator/construct gap |
| coroutine.lua | `coroutine.lua:11` | no `thread` type: `coroutine.running()` cannot return `(co, ismain)` |
| cstack.lua | `expression nested too deeply (limit 200)` | parser depth cap too low / C-stack driven |
| db.lua | `db.lua:33` | `debug` library surface (`getlocal`, `setlocal`, uservalues) |
| errors.lua | `errors.lua:54` | error message text and position prefixes |
| events.lua | `events.lua:15` | `local _ENV` redirection (no upvalues) |
| gc.lua | `gc.lua:15` | `collectgarbage` is a stub: no `__gc`, no weak tables |
| gengc.lua | `gengc.lua:122` | generations: `incremental`/`generational` modes |
| goto.lua | `goto.lua:8` | `load` must return `nil, msg` for malformed code |
| literals.lua | `literals.lua:9` | `load` returning a chunk that runs (`assert(load(x), "")()`) |
| locals.lua | `locals.lua:75` | `debug` upvalue API |
| math.lua | `math.lua:188` | float formatting / `%a` and integer edge cases |
| nextvar.lua | `nextvar.lua:260` | `next` over `_G` (order + `find`) |
| pm.lua | `pm.lua:148` | pattern matcher corner cases (`%f`, balanced, captures) |
| sort.lua | `sort.lua:16` | error text from the sort comparator |
| strings.lua | `strings.lua:51` | `string.format` / `%q`, `%a` |
| tpack.lua | `invalid format option 'X'` | `string.pack` alignment options (`X`, `x`, `!`, `c`) |
| utf8.lua | `utf8.lua:99` | `utf8.len` must return `nil, errpos` on invalid input |
| vararg.lua | `bad argument #3 to 'unpack'` | `table.unpack` index normalization |
| verybig.lua | `cannot open file` | needs the suite's generated fixture |

## Fixed in this pass (all verified against the reference)

Each of these was found by the suite or by the stdlib surface probe, and each
moved a file's first divergence later (or removed it):

1. **`math.fmod` used floored semantics.** `math.fmod(-7,3)` answered `2`;
   Lua's is C `fmod`, sign of the dividend, so `-1`. Integer `/` and `%` with
   `y == -1` also overflowed int64 (`0xC0000095` on Windows) — now wrap.
2. **`math.tointeger("3")` returned nil.** Strings are coerced like
   `lua_tointegerx`; `"010"` stays ten, not C octal.
3. **Bitwise ops coerced strings.** `"0x10" | 0` evaluated to 16; Lua raises.
   Arithmetic still coerces (`"10"+1 == 11`), so the coercion is now applied to
   non-bitwise operators only.
4. **Caught error messages began with a NUL.** `pcall` handed out a string
   pointing into the mutable `L->err` buffer and then zeroed `err[0]`; the
   message is now interned before the buffer is cleared.
5. **`assert` reported no position.** Now `chunk:line: message`, which is what
   made the suite's failures locatable in the first place.
6. **`getmetatable("")` returned nil.** The string metatable existed but was
   never reachable, so `bwcoercion.lua` — and every `smt.__band`-style
   metamethod — was dead. `bwcoercion.lua` now passes.
7. **String ordering used `strcmp`.** `'alo\0alo' < 'alo\0b'` was false; the
   compare is now length-aware (`memcmp` over `min(len)` then length).
8. **Integer comparison went through `double`.** `minint < minint+1` was false;
   int64 pairs now compare exactly.
9. **Hex literals above 2^63 became floats.** `0xFFFFFFFFFFFFFFFF` must be `-1`;
   the hex path now accumulates in `unsigned long long` and wraps.
10. **Missing stdlib entries**: `utf8.charpattern`, `io.flush`, `package.config`,
    `package.preload`, `package.searchers`, `_ENV` bound to the globals table,
    and a real `require` that searches `package.path` (this is what let
    `bwcoercion.lua` load at all).
11. **`type()`/`tostring()` with no argument returned values** instead of raising
    `bad argument #1 ... (value expected)`.
12. **Default C stack overflowed.** One C frame per Lua call means the default
    Windows 1–2 MB stack dies on `calls.lua`; the runner links with 32 MB.

## The ranking that follows

Biggest lever first, because each unblocks several files at once:

1. **A `thread` type** (`coroutine.running`, status strings, resume/close) —
   coroutine.lua, and the events/gc areas that assume it.
2. **Real upvalues** — `_ENV` redirection (events.lua), `debug.getupvalue` /
   `setupvalue` (locals.lua, db.lua), closures (closure.lua's hang).
3. **`debug` library** over that frame model — db.lua, locals.lua, cstack.lua.
4. **`string.format` `%q`/`%a` and `string.pack` alignment** — strings.lua,
   math.lua, tpack.lua. Contained, no VM change.
5. **`load` returning `nil, err` on syntax errors** — goto.lua, literals.lua.
6. **Pattern matcher corner cases** — pm.lua.
7. **GC**: weak tables and `__gc` — gc.lua, gengc.lua. Largest single change;
   last.

## Reproducing

```bash
curl -O https://www.lua.org/tests/lua-5.4.8-tests.tar.gz
tar xzf lua-5.4.8-tests.tar.gz          # next to the repo, or set WUA_LUA_TESTS
make official                            # all 33 files
python3 tests/official_suite.py strings pm   # named files only
```

## Fixed in this second pass (2026-11-29, later)

11. **`utf8.len` accepted malformed sequences.** The decoder only checked the
    lead byte, so `utf8.len("abc\xE3def")` counted `\xE3` + `def` as one
    three-byte character and returned 5. It is now strict like `lutf8lib`:
    continuation bytes must be 0x80..0xBF, and overlong forms, surrogates and
    >0x10FFFF are rejected — returning `nil, <byte position>`. That is the
    block utf8.lua:99 asserts on.
12. **`string.format("%d", 3.5)` truncated silently.** Lua 5.4 requires an
    exactly representable integer and raises "number has no integer
    representation"; Wua answered 3. `%d`/`%i`/`%u`/`%o`/`%x`/`%X` now raise,
    while `3.0` still formats as `3`.
13. **`string.format("%a", 1.0)` printed C's full mantissa**
    (`0x1.0000000000000p+0`). Lua prints the shortest form `0x1p+0`; trailing
    mantissa zeros are dropped when no precision was given.
14. **Coroutines were not threads to Lua.** A coroutine handle is a table with
    a hidden `_co` pointer, so `type(co)` said "table" and
    `coroutine.running()` returned nil for the main thread. Handles are now
    flagged (`is_thread`), so `type()` is "thread", `tostring()` is
    `thread: 0x...`, and `coroutine.running()` returns a real handle plus
    `ismain`. `coroutine.resume(main)` returns false + "cannot resume
    non-suspended coroutine" instead of raising, `coroutine.status(main)` is
    "running"/"normal", `coroutine.isyieldable(co)` answers about the handle it
    is given, and `coroutine.close` exists (raising for running/normal, as Lua
    does). coroutine.lua now advances from line 11 to its to-be-closed section.

## utf8, second round (same day)

Item 11 above was only the first layer. Driving utf8.lua against `lua54ref`
case by case turned up four more disagreements, all fixed and pinned by 16
checks in `tests/wb_lv_script_test.c`:

15. **`utf8.codepoint` and `utf8.codes` stopped silently on a malformed byte.**
    They must raise "invalid UTF-8 code" — `pcall(utf8.codepoint,"a\xFF",1,2)`
    returned values where the reference raises, and `for c in utf8.codes(s)`
    finished normally on `"ab\xFF"`.
16. **The `nonstrict` argument was ignored** (4th arg of `utf8.len` /
    `utf8.codepoint`). Surrogates and code points above 0x10FFFF are legal when
    it is true and an error when it is false; the decoder now takes the flag.
17. **`utf8.offset` semantics.** Position out of range must raise (it returned
    a clamp), walking forward must reach `len+1` (`utf8.offset("alo",2,3) == 4`,
    2,3 → nil before), a negative walk that runs off the start must be nil
    (`utf8.offset("alo",-4)` was 1), and starting *inside* a character must
    raise "initial position is a continuation byte" — except for `n == 0`, which
    is precisely the "which character contains this byte" question.
18. **`utf8.len` / `utf8.codepoint` bounds and positions.** Lua's `u_posrelat`
    (negative positions count from the end) is now implemented instead of
    clamping to 1, and the argument errors carry Lua's numbers: the start is
    argument #2 and the end #3, with the messages "initial position out of
    bounds", "final position out of bounds" and "out of bounds".

**utf8.lua still does not pass.** Its current first failure is an uncaught
"invalid UTF-8 code" further in the file, so the remaining gap is inside the
suite's own `check()` matrix rather than in an API entry point. The differential
matrix (offset/len/codepoint/codes × valid, nonstrict, malformed) now matches
the reference exactly, which is what the 16 pinned checks assert.

## collectgarbage: the option set, not a stub (same day)

`gc.lua` and `gengc.lua` were both blocked on `collectgarbage` answering 0 to
every option. It now implements Lua 5.4's contract:

19. **Modes.** `collectgarbage("incremental")` / `("generational")` return the
    PREVIOUS mode name; `gc.lua` checks that four times in its first block. Wua
    has a single mark/sweep cycle with no generational split, so both modes run
    the same collector — but the mode is tracked and reported, so a script
    follows the branch it asked for.
20. **`isrunning` / `stop` / `restart`.** These are honoured against the same
    flag that gates automatic collection, instead of always answering true.
21. **`count` drops after a cycle.** It used to report bytes ever paid to the
    arena, which only grew; `gc.lua`'s `dosteps()` asserts the number falls.
    The collector now measures a live-set estimate (reachable tables plus their
    entry arrays) at each sweep and reports that plus everything allocated
    since. It is an estimate and it is much larger than Lua's number for the
    same program (the arena keeps table capacity), which is called out here
    rather than dressed up as parity.
22. **`step`.** `step(0)` forces a full collection (scripts use it to drive a
    cycle), and `step(n)` spends one cycle's work in n-unit slices, so the
    number of steps a script counts is proportional to the slice size —
    `dosteps(10) < dosteps(2)` and `dosteps(20000) == 1`, exactly as `gc.lua`
    asserts. The work budget per cycle is a fixed 100 units because Wua's live
    estimate is ~500x Lua's, and sizing the cycle from it made a 20000-unit step
    take three iterations.

Effect on the suite: `gengc.lua` passes again (and now for real — the first
"pass" was against a build before the live-set change), `gc.lua` advances from
line 15 to line 262 ("clearing tables", "weak tables"), and `closure.lua` runs
instead of hanging.

## Arity, unpack overflow, and the depth limits (same day)

23. **`table.insert` accepted the wrong number of arguments.**
    `table.insert({}, 2, 3, 4)` must raise "wrong number of arguments to
    'insert'" before the position is looked at, and `table.insert({}, 1, 2, 3)`
    must raise too; Wua inserted in one case and reported a position error in
    the other (sort.lua:16).
24. **`table.unpack` overflowed its count.** `unpack(t, 0, math.maxinteger)` and
    `unpack(t, math.mininteger, math.maxinteger)` computed `j - i + 1` in
    int64, wrapped negative, and returned nothing where Lua raises "too many
    results" (sort.lua:48-52). The span is computed in unsigned arithmetic now.
25. **An explicit `nil` index meant "number expected".** `table.unpack(args, 1,
    args.n)` with `args.n == nil` must use the default (`luaL_optinteger`);
    Wua raised (vararg.lua).

## The depth limits are a stack budget, not a language constant

`WB_LV_MAX_EVAL_DEPTH` / `WB_LV_MAX_CALL` were 200/190. Raising them to 600 with
the interpreter on a **default 1 MB stack** turns a clean error into
0xC00000FD — measured, both for a 550-deep recursion and for the whole of
vararg.lua/cstack.lua — so the defaults stay at 200/190 and both macros are now
`#ifndef`-guarded for a host that gives the interpreter a large stack.

`tests/official_suite.py` builds with `-Wl,--stack,33554432` and therefore passes
`-DWB_LV_MAX_EVAL_DEPTH=2000 -DWB_LV_MAX_CALL=2000`. That is honest about what
it measures but it does **not** unblock vararg.lua/cstack.lua: they still report
"expression nested too deeply (limit 2000)", because Wua charges an eval level
per nested **argument evaluation**, so its depth counter climbs far faster than
Lua's call depth. Fixing those two files needs the call path to evaluate
arguments iteratively rather than recursively — a structural change, not a
constant.

26. **Integer/float comparison went through `double`.** Lua compares an integer
    with a float exactly: `math.maxinteger == math.maxinteger + 0.0` is **false**
    (the sum rounds to 2^63, which is not the integer 2^63-1), and anything above
    2^53 is ordered by value, not by rounded value. Wua converted both sides to
    `double`, so that comparison was true and near-2^53 orderings were wrong.
    Equality and the four orderings now use luaV_lessthan's rules: a float that
    is not integral or lies outside the int64 range can only lose against an
    integer, and NaN compares false everywhere. `math.lua` advances 188 -> 275.


## Locals that hold nil did not exist (the structural one)

Wua's runtime environments are tables, and `wb_lv_table_set(t, k, nil)` deletes
`k`. So a local declared without a value -- `local a`, or `local a = nil` --
registered **nothing at all**:

```lua
local a
a = 3
local a = nil
print(a)        -- Lua: nil      Wua: 3
print(_G.a)     -- Lua: nil      Wua: 3
```

Reads fell through to the global of the same name and writes landed there too.
That is why `constructs.lua:166` reported `a == 3` instead of 5050 while the same
loop isolated in a fresh chunk worked: inside the file a *global* `a` had been
assigned earlier, so the loop's `local a = nil` never took effect and
`while not a` saw 3.

Fix: a private sentinel table (`L->nil_local`) stands for "declared, value nil"
inside environment tables. `env_set` stores the sentinel instead of deleting,
`env_get` translates it back to nil and *stops* at that scope, `env_assign`
treats it as declared. Environment tables are not `_ENV`, so the marker is never
visible to scripts; `_ENV.e` stays nil where it used to leak 3.

## `repeat`'s `until` condition is scoped inside the body

`repeat local x = 1; n = n + 1 until x + n > 2` reads the body's `x` on every
iteration in Lua. Wua evaluated the condition in the *enclosing* env, so `x` was
nil ("attempt to perform arithmetic on a nil value") and `locals.lua:64` -- which
uses exactly that shape -- looped until the writer gave up. `N_REPEAT` now runs
the body in a fresh scope per iteration (so body locals reset, as in Lua),
evaluates the condition in that scope, and clears the goto flag on a plain
`break` instead of letting it propagate as a jump.

Measured after the two fixes: `constructs.lua` 166 -> 182, `locals.lua` 75 (back
to a real assertion from a hang), and both probes above match `lua54ref`
exactly. `make test` 58 / 0, `make test-script` 69 / 0 (9 new checks).


## select, zero results, and the auto-GC schedule

27. **`select` clamped, it did not raise.** Lua clamps a *positive* index past
    the end (`select(5, 'a', 'b')` returns nothing) and raises "index out of
    range" only for zero or a negative index that runs off the front. Wua raised
    for both, which broke constructs.lua's `select('#', ...)` helpers.
28. **Zero results looked like one nil.** `wb_lv_multi_value(L, v, 0)` returned a
    plain nil, so `pcall(select, 3, 'a', 'b')` produced `(true, nil)` instead of
    `(true)` and an empty `return` looked like `return nil`. It now returns a
    real zero-value result.
29. **The auto-GC schedule was exponential.** The arena is bump-only, so
    `arena_bytes` counts everything ever allocated; doubling it as the next
    threshold made collections exponentially rare, and gc.lua's "pace" loop
    (which waits for `count` to fall) ran until killed. The next collection is
    now scheduled a fixed 512 KB of allocation away, plus half the live set
    capped at 2 MB.

## repeat bodies: one scope, refreshed per iteration

Per-iteration environments are what Lua semantics want (a closure created inside
the body captures that iteration's variables), but allocating an env plus two
tables per iteration kept the live-set estimate climbing: `count` reached 389 MB
and never fell, so gc.lua's pace loop still ran forever. The body scope is now
allocated once and its tables are refreshed each iteration, which resets body
locals exactly as a fresh scope would for everything except **closure capture
across iterations**.

That deviation is real and measured: closure.lua reaches 253 with per-iteration
scopes and 193 with the shared one. The next step there is to find what roots a
popped env -- dead per-iteration scopes survived a collection, which is why the
cheap fix was needed in the first place.


## The loop-scope leak: `new_env` per iteration, `env_pop` once

`N_FORNUM` (both branches) and `N_FORIN` pushed a scope for every iteration and
popped exactly one after the loop. The env stack therefore grew by *N-1* entries
per loop run, and the collector walks that stack as a root — so every iteration's
scope, and everything in it, stayed reachable forever:

    local function C() return collectgarbage("count")*1024 end
    local a0 = C(); for k=1,10000 do local b={} end; collectgarbage()
    print(C() - a0)      -- was 13,919,232 bytes (1.4 KB per iteration), now 0

All three loops now pop inside the iteration. Measured after the fix: numeric
`for`, generic `for`, `while` and `repeat` bodies all report 0 growth over 10k
iterations.

## What that exposed: loop temporaries stay on the value stack

With the leak gone, gc.lua's weak-key section fails at line 261 instead of 314 —
`for k,v in pairs(a) do assert(k==v or k..'#'==v)` concatenates a table, meaning a
`{}` key created in an earlier `for` body survived the collection. Previously an
automatic collection *inside* that loop advanced the mark epoch and made those
keys dead by accident. They are still reachable through `L->stk`: the evaluator
never unwinds the value stack at statement boundaries, because `L->sp` also
carries state across statements.

An attempt to reset `L->sp` after each statement in `N_BLOCK` broke far more than
it fixed (gc.lua fell to 123, gengc.lua to 102, closure.lua to 9, and a plain
arithmetic test errored), so that was reverted. The value stack needs its own
discipline -- save/sp restore around a statement *and* a stack that has nothing
else living on it -- before weak tables can be trusted.

## repeat: shared body scope for now

A fresh env per `repeat` iteration gives the right closure semantics
(closure.lua reaches 253) but makes gc.lua hang: its "pace" loop waits for
`count` to fall and never sees it. Both configurations leak nothing after the
loop fix, so this is a collector-progress question rather than retention. The
shared, per-iteration-refreshed scope is the safe side of that trade: gc.lua runs
to 261 and closure.lua sits at 193 until the value-stack work lands.


## `load`'s env argument, and `debug.getupvalue`'s `_ENV`

30. **`load(chunk, chunkname, mode, env)` ignored `env`.** The chunk read and
    wrote `_G` instead of the table the caller handed in (locals.lua:82). Wua
    models `_ENV` as the function's defining scope, so a loaded chunk now gets a
    scope whose table IS that env, marked `custom_env`: unresolved reads and
    writes land there and do **not** fall through to the real globals.
31. **`debug.getupvalue` was a stub returning nil.** A chunk's only upvalue in
    Lua 5.4 is `_ENV`, so that is what it reports — the real globals, or the
    table `load` was given. Any other index honestly answers nil rather than
    inventing a name: Wua's closures capture an environment, not a list of
    upvalues, so a real `getupvalue(f, 2)` needs closure-capture bookkeeping
    first.

Measured: `load('return a', nil, nil, {a=7})()` reads 7, `load('b=5', nil, nil,
c)` writes `c.b` and leaves `_G.b` nil, and locals.lua advances 75 -> 148.


## The extra pop that unrooted every enclosing local

The per-iteration fix above left `N_FORNUM`'s original trailing `env_pop(L)` in
place, so every numeric `for` loop popped one scope too many -- and that pop hit
the *enclosing* scope. Chunk-level locals stopped being GC roots the moment any
`for` loop had run, which is why weak tables silently stopped being swept after
a loop and a `{}` key inserted in a loop body survived every collection:

    local A = {}; setmetatable(A, {__mode='k'})
    for i=1,10 do A[{}] = i end
    collectgarbage()
    -- before: 10 entries survive, and [gc] debug showed weak=0 (A never marked)
    -- now:    0 entries survive

With that pop removed, gc.lua's weak-table sections pass again (314) *and* the
loop leak stays fixed, so both halves of the scope work are in place. Measured
with a temporary `[gc] epoch/tables/weak/dropped` trace, since "the keys survive"
has three plausible causes and only the trace distinguishes them.


## `next` after a delete, and `package.loaded`

32. **`next(t, k)` with an absent key returned nil instead of raising.** Lua
    raises `invalid key to 'next'` — but it also *tolerates* the key you are
    iterating over being deleted, which is the part that bit: a plain
    present-or-raise check broke `for k in pairs(t) do t[k] = nil end`. Deleted
    slots now keep the key's identity with `dead = 1`: `tfind` can still locate
    the position for `next`, the value is nil so lookups see nothing, the marker
    does not keep the key alive for the collector, and `wb_lv_table_next` returns
    -1 (key absent → raise) vs 0 (end of traversal).
33. **`package.loaded` was filled before the libraries existed.** The package
    block runs in `wb_lv_new`, before `wb_lv_openlibs` registers `string`, `math`
    and friends, so every lookup found nil and only `package` itself was cached.
    nextvar.lua walks `_G` clearing globals that are absent from
    `package.loaded`, so `package` was cleared and the next lookup indexed nil.
    The table is now populated at the end of `wb_lv_openlibs` and matches the
    reference exactly (`_G, coroutine, debug, io, math, os, package, string,
    table, utf8`).

Measured: `pcall(next, {10,20}, 3)` → false, "invalid key to 'next'";
`for k in pairs(t) do t[k]=nil end` visits every key (5 sequence + 3 hash);
nextvar.lua 8 -> 456.


## `table.remove`: the position rules

34. **`table.remove` clamped instead of validating, and deleted at the wrong
    index.** Lua's position defaults to `#t` and is checked
    (`(unsigned)pos - 1 <= #t`, so `#t + 1` is legal and removes nothing);
    the entry deleted is the position the shift loop ends on, not `#t`. Wua
    clamped out-of-range positions and always deleted `#t`, so
    `table.remove(a, #a+1)` silently dropped the last element and a removal at
    index 0 of an empty table was unreachable (nextvar.lua:456, 460, 477).
35. **`#t` counted deleted keys.** With the dead-key scheme above, `ipres` found
    the dead entry and reported one element too many, so the *second*
    `table.remove` in a row returned nil. The length now ignores dead slots.

nextvar.lua: 456 -> 488.


## The table library and proxies

36. **`table.insert/remove/sort/concat/unpack` ignored metamethods.** Lua 5.3+
    requires these to work on a proxy with `__index`, `__newindex` and `__len` —
    nextvar.lua builds one (`setmetatable({}, {__len=..., __index=t,
    __newindex=t})`) and runs the whole table library through it. Wua went
    straight to the raw hash, so every operation hit the empty proxy instead of
    the backing table. The library now uses `tgeti`/`tseti`/`tlen` helpers that
    dispatch through the metamethods when a metatable is present and take the raw
    path otherwise.

nextvar.lua: 488 -> 519 through the proxy section.


A note on the proxy helpers: they dispatch **unconditionally** when a metatable is
present. Lua's own rule is narrower (`__index` only for an absent key,
`__newindex` only when the table does not already hold the key), and applying
that rule here made `table.remove` on an all-virtual proxy silently fail to clear
the backing table (`#t` stayed 10 where nextvar.lua:500 wants 2). These helpers
serve library operations, not user assignments, so they take the proxy's view
either way; the cost is visible at nextvar.lua:519, which counts `__newindex`
calls and sees more than the 10 real inserts.


## `__newindex` fires only for absent keys -- and two unbounded probes

37. **`wb_lv_setindex` dispatched `__newindex` unconditionally.** Lua fires it only
    when the table does not already hold the key. `nextvar.lua:519` counts the
    calls: 10 inserts under the correct rule, 55 with the unconditional one (each
    positional insert shifted its whole array through the metamethod). The
    library helpers (`tseti`) keep an unconditional path, because a library write
    must reach a proxy's backing table even when the proxy itself has no raw
    entry -- that is the slot `table.remove` clears.
38. **Two probes spun forever.** Deleted keys live on as tombstones, so
    `for i=1,1000 do a[i]=i; a[i-1]=nil end` fills every slot with used-but-dead
    entries. Both `tfind`'s open-addressing walk and `table_set`'s free-slot scan
    looped until something freed a slot, and nothing ever did -- nextvar.lua hung
    at `#a`. The scans are bounded by capacity now, and an insert that finds no
    free slot rehashes (which drops the tombstones).

nextvar.lua: 519 -> 619.


## Numeric `for`: integer loops with float limits

39. **A float limit demoted the loop to floats.** Lua 5.4 makes the loop an
    integer loop when the control variable starts as an integer and the step is
    an integer; a float *limit* is only floored (positive step) or ceiled
    (negative step) and clamped to int64. So `for i = 1, 10.9` yields integers,
    and `for i = 0, " -3.4  ", -1` runs four times. Wua had one rule ("all three
    are integers") and produced floats where the suite expects integers
    (nextvar.lua:643-661).
40. **A limit outside int64 never terminated.** `for i = math.mininteger,
    -10e100` and `for i = math.maxinteger, 10e100, -1` must not run at all;
    clamping the limit to INT64_MIN/MAX made them run once. An out-of-range limit
    on the far side of the start now marks the loop empty (nextvar.lua:670-671).
41. **Numeric strings in a numeric `for` raised.** `for i = "10", "1", "-2"`
    coerces in Lua; Wua raised "'for' initial value must be a number". Strings are
    coerced through the same helper arithmetic uses, and only strings -- coercing
    everything turned integer loops into float loops.

nextvar.lua: 619 -> 682.


## Integer `for` near the int64 ends: count the iterations

42. **`i <= limit; i += step` overflows.** `for i = math.mininteger,
    math.maxinteger, math.maxinteger` must run exactly three times
    (mininteger, -1, maxinteger-1) and stop, where stepping wrapped and the
    comparison decided on garbage. The loop now counts its iterations the way
    `luaV_forprep` does (unsigned arithmetic, so INT64_MIN as a step is handled)
    and derives each value as `start + k*step` in unsigned arithmetic, which is
    the same modular result Lua produces.

nextvar.lua now **passes** (rc=0, "OK").


## Attributes, const enforcement, and the shape of an error message

43. **Any attribute name was accepted.** `local x <XXX> = 10` is a syntax error in
    Lua 5.4 ("unknown attribute 'XXX'"); Wua took the name and moved on.
    `const` and `close` are now the only accepted names.
44. **`<const>` was recorded but never enforced.** `local x <const> = 20; x = 10`
    loads, then assigns. Lua rejects it at compile time. The parser keeps a
    scoped list of locals with their attribute; an assignment whose target is a
    bare name resolves to the newest declaration (so shadowing works) and raises
    "attempt to assign to const variable 'x'" if that declaration is
    `<const>`/`<close>` -- including from a nested function, as Lua does.
45. **`load`'s error message came back empty or as garbage.** The driver returns
    `L->err` itself; `load` interned that pointer and then cleared the buffer on
    the next line, and `wb_lv_str` borrows rather than copies. The message is
    copied into the arena before the clear.
46. **Errors printed `message (line N)`, not `chunk:line: message`.** The suite
    matches on the Lua shape (`checkload` looks for `:1: unknown attribute ...`).
    `wb_lv_error` and `wb_lv_perr` now share one formatter that hoists the
    position to the front and strips the old trailing suffix; a message that is
    already positioned (an `assert` re-raising what it was given) is left alone
    instead of being prefixed twice.

constructs.lua: 10 -> 306, locals.lua: 82 -> 148.


## debug.getinfo, the AST pool ceiling, and collector pacing

47. **`debug.getinfo` was a stub.** It returned a table with `source`, `what` and
    zeros -- no `name`, no `func`, no `nparams`, and it ignored the `what` string
    that says which fields the caller wants. constructs.lua:306 asks for
    `debug.getinfo(1, "n").name == 'F'` inside `local function F`. The VM now
    tracks the executing function (`L->cur_fn`, saved and restored around every
    call, including tail calls); getinfo describes level 1 from it and refuses
    levels it does not have rather than inventing a table.
48. **The AST pool was a fixed 65,536 nodes for the whole process.** The 65,536th
    node made every later `load()` fail with "out of AST pool" -- constructs.lua
    compiles 200,000 chunks (one per short-circuit case) and died at 32,000 with
    `load` returning nil, so the next line called a nil value. Nodes are never
    freed and the AST is held together by raw pointers into the block, so the
    block cannot be reallocated: a full block is now chained and the parser's
    current block moves to the new one. 70,000 `load()` calls now all succeed.
49. **Collections were paced at a fixed 2 MB of allocation.** With 200k live
    tables that means a full mark-and-sweep every 2 MB, i.e. quadratic in live
    objects: 32k entries took 1.1 s against the reference's 8 ms. The pacing is
    now proportional to the live set. (Part of the remaining gap is plain
    interpreter speed, not collection -- recorded here rather than hidden: 32k
    inserts still take 0.17 s against 0.007 s.)

constructs.lua now **passes** (rc=0, "OK").


## `table.move`, `table.sort`, and `#t` with a metamethod

50. **`table.move` ignored its destination argument type and the metamethods.**
    `table.move(t, 1, 2, 3, 4)` must raise (argument #5 is not a table); Wua
    silently moved inside `t`. Reads must go through `__index` and writes through
    `__newindex`, and the two range checks are ltablib's own:
    `f > 0 || e < maxinteger + f` ("too many elements to move") and
    `t <= maxinteger - n + 1` ("destination wrap around"). The bound is not an
    element count, which matters: `table.move(t, 1, maxinteger, 0)` is legal and
    intended to loop, while `table.move({}, 0, maxinteger, 1)` raises
    (sort.lua:170-185 tests both).
51. **`#` threw away a non-numeric `__len`.** `__len` returning `'abc'` makes
    `#t == 'abc'` in Lua; Wua converted it to a number, got 0, and
    `table.insert` then "succeeded" on that table. `#` now returns the
    metamethod's value unchanged, and the table library applies luaL_len's
    numeric rule -- "object length is not an integer" (sort.lua:69-75).
52. **`table.sort` was a hand-rolled quicksort.** It had no comparator-validity
    bounds, so a comparator that is not a strict weak order walked off the array
    (sort.lua:204 wants "invalid order function for sorting"), no "array too
    big" check for a `__len` of maxinteger (it tried to allocate that much and
    crashed), and its default order was a string/double compare instead of the
    `<` operator -- so `table.sort` on tables with `__lt` produced garbage and
    integer keys beyond 2^53 compared wrongly. It is now ltablib's auxsort and
    partition, index for index, over a value array.

sort.lua now **passes** (rc=0, "OK").


## Numbers: NaN ordering, int/int equality, literals, and tonumber

53. **`NaN > x` was true.** The ordering code derived "greater" as `!le`, which
    is true for NaN because every comparison with NaN is false. Each of `<`,
    `>`, `<=`, `>=` is now computed explicitly (`math.lua:275`: `not (0/0 >
    mininteger)`).
54. **`==` on two integers went through `double`.** mininteger and
    mininteger+1 have the same double value, so they compared equal
    (math.lua:341). Integer pairs compare exactly now.
55. **`9223372036854775807` was lexed as a float.** The decimal accumulator was
    signed and rejected anything above `INT64_MAX/10`, i.e. every literal with
    more than 19 digits including maxinteger itself; the accumulator is unsigned
    with an explicit overflow flag now, and only a genuinely out-of-range decimal
    becomes a float (2^63 and up).
56. **`tonumber("9223372036854775807")` returned mininteger.** The string was
    converted through a double and cast back, and 2^63 does not fit that cast.
    `str2num` now builds integers in unsigned arithmetic like `luaO_str2num`:
    hex wraps modulo 2^64 (`0xFFFFFFFFFFFFFFFF` is -1) and an overflowing decimal
    falls through to the float conversion, so `tonumber(incd(maxint))` is the
    float 2^63 (math.lua:355).
57. **The "no integer representation" error did not name the operand.** Lua
    appends luaG's varinfo -- `number (field 'huge') has no integer
    representation` -- which is what math.lua:293 matches on. The evaluator
    remembers the operand nodes of the expression being evaluated and formats
    `(field 'x')`, `(constant 'n')`, `(local|global 'x')` on demand.

math.lua: 275 -> 403 through this batch (and 47 -> 355 earlier).


## `tonumber`: hex floats, base-10 rules, and what is not a number

58. **Hex floats were unparseable.** `strtod` reads the integer part of
    `0x...f.0` and stops at the dot, so `tonumber("0x"..rep("f",13)..".0")` was
    nil. A hexadecimal float parser accumulates 16 significant digits and tracks
    the rest as a power of two, so 500-digit mantissas do not overflow, and it
    handles the leading-zero fraction case (`0x0.0001` is 16^-4, not 0).
59. **The base-argument form rejected surrounding spaces.**
    `tonumber('  001010  ', 2)` must be 10.
60. **`tonumber` accepted things Lua rejects.** An embedded NUL
    (`tonumber("1\0")`) parsed as 1 because the string stopped there; `inf` and
    `nan` parsed because `strtod` accepts them (Lua's grammar does not -- a
    number must start with a digit, or a `.` followed by one); and an explicit
    `nil` base was read as base 0 and raised "base out of range".

math.lua: 403 -> 659.


## The math library, end to end

61. **`math.atan(y, x)` ignored its second argument** -- atan2(1,0) is pi/2, not
    pi/4 (math.lua:659).
62. **`floor`/`ceil` always returned an integer.** lua's `pushnumint` yields an
    integer only when the result fits: `math.floor(1e50)` must stay a float
    (math.lua:691).
63. **`math.tointeger` truncated.** lua_tointegerx is F2Ieq -- exact -- so
    `math.tointeger(math.pi)` is nil (math.lua:709). The truncating conversion is
    still right for the places that index tables.
64. **`math.max`/`math.min` had no argument check and double-compared.** With no
    arguments they must raise "value expected"; otherwise they reduce with the
    `<` operator, which compares integers exactly and dispatches `__lt`.
65. **`math.random` was not Lua's generator.** math.lua seeds 1007 and asserts the
    first values (`math.random(0) == 0x7a7040a5a323c9d6`, and a float built from
    the high bits), so the generator IS the specification: `math.random` is now
    xoshiro256** with lmathlib's `setseed`, `project` and `I2d`, `random(0)`
    returning a full-width integer, and `random(m, n)` raising "interval is
    empty" for m > n.

math.lua now **passes** (rc=0, "OK").


## Patterns and string slicing: bytes, not C strings

66. **`%z`/`%Z` were missing from the character classes** (pm.lua:148).
67. **`string.gsub` truncated a replacement at the first NUL.** The replacement was
    walked as a C string, so `utf8.charpattern` -- `[ -Â-ý][-¿]*`,
    which starts with a NUL inside the bracket -- became `[`. Every pattern
    adapted through pm.lua's `PU` helper was wrong (pm.lua:157).
68. **`utf8.charpattern` borrowed a stack array.** The bytes were right
    (`static` now) but the value pointed at a buffer that had gone out of scope.
69. **`string.gmatch` advanced past empty matches instead of rejecting them.** A
    match ending where the previous one ended is rejected and the scan advances
    one byte; advancing directly produced two matches per boundary
    (`-a--b--c-`, pm.lua:193).
70. **`string.sub`/`string.byte` computed offsets before clamping.** Positions are
    now clamped to the string the way lstrlib's `posrelatI`/`getendpos` do, so
    `string.sub(s, mininteger, maxinteger)` is the whole string rather than ""
    (the sum wrapped), and an empty interval returns NO values rather than one
    nil -- `string.char(string.byte(s, 1, 0))` must be `""` (strings.lua:98).
    `string.byte("hi", -3)` is also empty now: the end defaults to the raw start
    position, not the clamped one.

pm.lua: 148 -> 212, strings.lua: 51 -> 90+.


## Deleted keys must come back, and captures must fail loudly

71. **Re-inserting a deleted key did not revive the slot.** `t.a = 1; t.a = nil;
    t.a = 2` left `t.a` nil: the delete marks the slot `tomb = 1, dead = 1`, the
    re-insert cleared only `dead`, and `tfind` only matches a tombstone while it
    is also `dead` -- so the key became invisible and the next write added a
    duplicate. The revive clears the tombstone and recounts the key. (This is
    what made pm.lua's `dostring` chunks stop writing globals after line 203's
    `_G.a = nil; _G.roberto = nil`.)
72. **An invalid capture index was a failed match, not an error.**
    `string.gsub("alo", "(%0)", "")` must raise "invalid capture index %0";
    `check_capture` returned -1 instead, so the pattern simply did not match.
    It raises now, `matchstate` carries the interpreter for that, and gsub aborts
    its scan when the matcher has raised (it used to treat the error as
    "no match" and return the input unchanged).

pm.lua: 212 -> the capture-index checks; strings.lua: 136 -> 165.

73. **A lone `%` in a pattern or a replacement was silently literal.**
    `string.find(s, "%")` must raise "malformed pattern (ends with '%')", and a
    replacement escape that is not `%%`/`%1`-`%9` must raise "invalid use of '%'
    in replacement string" (pm.lua:257).
74. **`string.gsub` with no replacement returned nil** instead of raising
    `bad argument #3 ... (string/function/table expected)` (pm.lua:269).
75. **`%p` was not implemented in `string.format`.** Collectable values format as
    their address, everything else as `(null)`, and the same object must give the
    same string twice (strings.lua:165-174).

pm.lua: 257 -> 290, strings.lua: 165 -> 176.

76. **`gmatch` ignored its `init` argument** (pm.lua:321), and a start past the end
    must yield no matches at all rather than one empty match (pm.lua:341).
77. **A malformed pattern crashed or matched nothing.** `%b` without its two
    arguments, `%f` without `[`, an unclosed `[`, `(` without `)`, and `)` without
    `(` all read past the pattern end here (the `malform()` block crashed at
    `(.`); they raise lstrlib's messages now -- "malformed pattern (missing
    arguments to '%b')", "missing '[' after '%f' in pattern", "malformed pattern
    (missing ']')", "unfinished capture", "invalid pattern capture".
78. **A replacement TABLE was indexed raw**, so `__index` never ran
    (pm.lua:290).
79. **`%p` ignored width and flags** (`%10p`, `%-12p`, strings.lua:178).

pm.lua: 290 -> 436; strings.lua: 176 -> 194 (next: long strings are not
internalized, see below).

80. **Long strings are not internalized.** Lua internalizes only strings up to
    LUAI_MAXSHORTLEN (40); a longer one is a fresh allocation, which is
    observable through `string.format("%p", s)`: two equal long strings are
    distinct objects (strings.lua:194). Equality stays content-based, so the only
    cost is that long strings are no longer deduplicated.
81. **`%q` was a C-string formatter.** It stopped at the first NUL and wrote
    control characters as `\N`; lstrlib walks the value's LENGTH and writes
    `\0` (or `\003` when a digit follows, so the escape cannot merge with the
    next character).
82. **`gsub`'s count was wrong in two directions.** lstrlib counts every MATCH in
    `n`, but tracks a separate `changed` flag: a nil table value or a false
    function result keeps the original text, does not set `changed`, and makes
    gsub return the SUBJECT itself (so its identity survives a no-op gsub). Wua
    counted only realized replacements (3 instead of 2 for
    `gsub(s, "%w+", fn, 2)`) and returned a rebuilt string for a no-op, losing
    the identity pm.lua:413 checks.

pm.lua now **passes** (rc=0, "OK").

83. **`%q` was a C-string formatter for every type.** It quoted numbers
    (`"9223372036854775807"` instead of `9223372036854775807`), so
    `load("return " .. string.format("%q", v))` did not round-trip. Integers print
    decimal (mininteger as hex, since it has no positive literal), floats print as
    hex floats `%a` for an exact round trip, infinities as `1e9999`/`-1e9999`,
    NaN as `(0/0)`, and tables/functions raise "value has no literal form".
84. **`%s` truncated at a fixed 512-byte buffer** and stderr, so a 2000-byte
    argument with `%20s` came back 518 bytes long (strings.lua:216). The temporary
    is now sized from the argument.
85. **`%s` with modifiers accepted embedded NULs**: lstrlib raises "string
    contains zeros" because the C formatter cannot see past them (strings.lua:240).
86. **A metatable `__name` was ignored when stringifying.** `tostring(t)` on a
    table whose metatable says `__name = "hi"` must be `hi: 0x...`, and
    `string.format("%.4s", t)` is `"hi: "` (strings.lua:250).
87. **`__tostring` returning a non-string was accepted**; Lua raises
    "'__tostring' must return a string" (strings.lua:253).

strings.lua: 176 -> the %a/%A block.

88. **`string.format` handed any specification to `snprintf`.** lstrlib validates
    it first: a specification longer than ~20 characters is "invalid format (too
    long)", each conversion admits only its own flags (`d`/`i` take `-+0 `, `s`
    takes `-` plus a precision, `c`/`p` take `-` and no precision), a width cannot
    start with `0`, an unknown conversion (`%t`, `%F`) raises "invalid conversion
    specification", `%q` takes no modifiers at all, and a missing argument is
    "no value" rather than nil (strings.lua:371-385).
89. **`table.concat` moved a C string, not bytes.** A separator or element holding
    NULs was cut, and the result was rebuilt with `wb_lv_str` (strlen), so
    `table.concat({'\0'}, '.\0.')` lost everything after the first NUL.
90. **`table.concat`'s loop incremented the key.** `for (k=i; k<=j; k++)` wraps at
    maxinteger, so `table.concat(t, "-", maxinteger-1, maxinteger)` walked into
    mininteger and errored on a missing element. The loop counts items now.

strings.lua: 194 -> 436 (the locale block).

91. **`os.setlocale` was a stub that always claimed success.** The suite guards
    whole blocks with `if os.setlocale("ptb", "collate") then ... end`, so a
    pretend success runs locale-dependent assertions the C library would have
    skipped. It calls the real `setlocale` now and returns nil when the locale is
    unavailable.
92. **String ordering ignored the locale.** lvm's `l_strcmp` compares with
    `strcoll` segment by segment (segments split at embedded NULs, which strcoll
    cannot see past); Wua used `memcmp` over the whole byte string, so once a
    collate locale was active the order of string keys was wrong
    (strings.lua:436).

strings.lua now **passes** (rc=0, "OK").

## 80. string.pack / unpack / packsize: widths, alignment, and the error surface

Measured against `tpack.lua` (now whole-file green). Divergences closed:

- **Wide fields read past the word.** `getint` shifted by `8*i` for *every* byte
  of an `i16` field, so bytes 9-16 shifted by >= 64 (undefined) and `u` was
  garbage. Only the low 8 bytes carry the value; the rest are checked as a sign
  extension. `putint` mirrors it (zero fill, then sign extend).
- **Sizes are validated, not clamped.** `i0`, `i17`, `s100`, `!0`, `!17` raise
  `integral size (N) out of limits [1,16]`, and a digit string that overflows
  `size_t` (`"c1"` + 40 zeros) is `invalid format` (`getnum`'s overflow check).
- **Alignment is a display of `min(size, maxalign)`, and must be a power of two**
  when greater than one: `pack("!4i3", 0)` is
  `format asks for alignment not power of 2`.
- **`!` without a number means alignment 1**, and with no `!` at all the default
  alignment is 1, so `X` pads nothing (`packsize(" b b Xd b Xb x") == 4`).
- **`X` looks at the immediately following character** — no whitespace skip —
  so `unpack("XI", ...)` is legal (size defaults to `sizeof(int)`) while
  `unpack("X i", ...)` is `invalid next option for option 'X'`.
- **Padding is zeroed.** realloc leaves alignment gaps uninitialised and the
  packed string then compares unequal to Lua's.
- **`s` prefixes may be up to 16 bytes** (`pack("s16", s)` writes a 16-byte
  length), and the length must fit: `pack("s1", 3000-byte string)` is
  `string length does not fit in given size`.
- **`c` fields**: a missing size is `missing size for format option 'c'`, a
  longer value is `string longer than given size`, a shorter one is
  zero-padded.
- **`z` fields**: a value containing a zero is `string contains zeros`; an
  unterminated subject is `unfinished string for format 'z'`.
- **`unpack` positions are relative** (`string.sub` rules, `-4` counts from the
  end) and must lie in `[1, #s+1]`; a truncated subject raises
  `data string too short` instead of returning a short list.
- **`packsize` is bounded by `INT_MAX`**: `format result too large`.

## 81. table.unpack yields no values for an empty range; utf8 uses the byte length

- **`table.unpack` returned one `nil` for an empty range.** Lua returns *no*
  values: `select('#', table.unpack({}))` is 0, and a forwarded
  `f(table.unpack(t))` must not gain an argument. This alone broke
  `utf8.lua:43` (`utf8.char(table.unpack(t))` on the empty string) and every
  similar forwarding idiom.
- **The utf8 library measured strings with `strlen`.** `utf8.len("\0abc")` was 0
  because the first byte is a NUL; `utf8.len`, `utf8.codepoint`, `utf8.offset`
  and the `utf8.codes` state now use the string's stored length.
- **`utf8.codes(s, lax)` passes the lax flag to its iterator.** Without it a
  string holding raw 5/6-byte sequences raised `invalid UTF-8 code` inside the
  iterator where Lua accepts them (`utf8.lua:75`).

`utf8.lua` is whole-file green.

## 82. `...` in a single-value position

`eval_impl` had no `N_VARARG` case, so it fell into the `default:` branch that
calls `exec()`, which re-enters `eval()` — the same node forever. The depth
guard then reported `expression nested too deeply (limit 2000)` for
`t[...]`, which is simply a vararg used as an index (`vararg.lua:48`).

Lua adjusts a non-final `...` to one value: `t[...]` keys on the first
argument, `local x = ...` binds the first. The case now returns `L->va[0]`
(or nil when no arguments were passed).

## 83. _ENV is a per-closure binding, not a global

Three divergences, all measured against `locals.lua`:

- **`_ENV` was a plain global**, so `_ENV = nil` at the top of `tracegc.lua` (which
  every official test requires) deleted `_ENV` for the whole program and
  `assert(_ENV == _G)` failed everywhere afterwards. Every function call now gets
  an `_ENV` scope entry holding the table its closure captured, which makes the
  assignment local again.
- **Unresolved names now resolve through `_ENV`**, as Lua compiles them:
  `do local _ENV = mt; A = 1 end` writes `mt.A`, not `_G.A`. Ordinary code is
  unaffected because its implicit `_ENV` entry is the globals table.
- **`debug.getupvalue(f, 1)` reports the captured `_ENV`**, the innermost one in
  the closure's defining chain, so a function built under `local _ENV = mt`
  reports `mt` (locals.lua:165).
- **`function foo() end` on a `<const>` local is now the same compile-time error
  as `foo = ...`** (locals.lua:192-193); the check existed only for the
  assignment form.

## 83-95: to-be-closed variables and the debug surface (locals.lua 148 -> 612)

- `<close>` locals are closed on **every** scope exit because `env_pop` is the single
  funnel: block exit, return, break/goto, per-iteration loop scopes, frame teardown
  and error unwinding all close in reverse declaration order.
- A generic `for k,v in f,s,ctl,close` takes the **fourth** value of its explist as a
  to-be-closed variable, and every expression before the last contributes exactly one
  value (evaluating only the last made `for k in next,{},nil,o1` pass a table as the
  iterator).
- A `return f()` is **not** a tail call when a to-be-closed variable is live: the
  frame must survive to close after the callee returns.
- `__close` may raise; that error replaces the one being unwound and is what the next
  handler (and the eventual `pcall`) sees. Handlers run inside their own catch because
  an error longjmps straight to the enclosing `pcall` otherwise.
- A `__close` that is missing or not callable at close time is an error
  ("attempt to call a nil/number value (metamethod 'close')"), not a silent skip.
- `pcall`/`xpcall` treat a pending error raised during frame teardown (no longjmp) as
  failure, drop the unwound frames *before* the handlers run (so `debug.getinfo(2).name
  == "pcall"`), and reset the stack budget so a message handler can run after a
  "stack overflow".
- Stack exhaustion reports PUC's message, `stack overflow`, not a Wua-specific one.
- `error(str)` prepends `chunk:line:`; `error(value)` raises the value unchanged.
- `debug.getinfo(level)` walks a real frame stack (Lua *and* C frames, tail-call aware,
  with the syntactic call-site name), and `debug.traceback` prints it. A `__close`
  handler frames itself as `in metamethod 'close'`.
- `debug.sethook(f, "r")` is implemented for the return event: the hook runs with a
  synthetic frame named after the function that returned.
- Divergences left in locals.lua: the section past line ~560 ("tbc inside close
  methods" / coroutine-yielding closers) still fails; `debug.sethook` does not
  implement line or call events; tracebacks show one line per frame, not exact ones.

## 96-104: scanner, globals, syntax errors, fibers (measured 2026-11-29)

`mingw32-make`-built binary vs `lua54ref.exe` on `lua-5.4.8-tests`, file by file:

- PASS (16): api, bitwise, bwcoercion, code, constructs, gengc, heavy, math, nextvar,
  pm, sort, strings, tpack, tracegc, utf8, vararg.
- FAIL (15): attrib (reaches :158), big, calls, closure, coroutine, cstack, db,
  errors (:74), events (:146), files, gc, goto (:8), literals (:252), locals (:560),
  verybig.

Landed this round:
- the scanner is length-driven (embedded NULs), identifiers are not truncated,
  equal long literals in one chunk share one object, `\z` skips `\v`/`\f`,
  long strings normalise CR/CRLF/LFCR to `\n`, CR-only chunks count lines.
- every syntax error carries PUC's ` near '<token>'` (unquoted for `<eof>`,
  `<number>` and strings), `load(s)` names chunks `[string "..."]`, `return` is
  the last statement of a block, `0 = 1` is a syntax error.
- `_ENV` is an upvalue of the main chunk too, `_ENV = t` redirects later
  lookups, and globals resolve through `__index`/`__newindex` proxies.
- numeric strings coerce for bitwise operators and `~`; a shift of >= 64 is 0.
- `error(str)` prefixes `chunk:line:`, `error(v)` keeps the value; `pcall`
  treats a `__close` error raised during teardown as failure; `xpcall` runs the
  message handler with the failing frames live and answers "error in error
  handling" when the handler itself dies.
- coroutine catches are per-fiber (`longjmp` across a fiber switch corrupted the
  heap); `debug.sethook(f,"r")` reports the returning function's name.
- to-be-closed variables: close on every exit path, chained `__close` errors
  replace the error being unwound, a `return f()` is not a tail call while a
  tbc variable is live.

Known gaps (documented, not fixed):
- duplicate labels (`::l1:: ::l1::`) are accepted.
- `coroutine.close` does not unwind a suspended coroutine (no `__close` run).
- C-stack probes in cstack.lua need PUC's "too complex" / "error in error
  handling" limits, not just a depth counter.
- `debug.sethook` implements only the return event; `debug.getinfo` reports
  one line per frame, not exact ones.

## 106: chunk names, call-site names, and the line hook

- A chunk runs with its own name and a fresh line counter; the tail-call path
  sets them too (it enters the call loop directly). Error prefixes strip the
  '@file' / '=name' markers, and an already-positioned message is not
  prefixed twice.
- `debug.getinfo(f).short_src` follows PUC's luaO_chunkid: '=' verbatim, '@'
  loses the prefix and truncates at the front to "...<tail>", anything else
  wraps as `[string "..."]`; an empty explicit name is `[string ""]` and a
  chunk starting with a line break is `[string "..."]`. The formatted name is
  interned — it was pointing into getinfo's stack frame and Lua read garbage.
- `namewhat` is tracked per call site: local vs global (by checking the scope
  chain), "field" for `t.x()`, "method" for `t:x()`.
- STILL OPEN: `debug.sethook(f, "l")` fires no line events for a loaded chunk,
  so db.lua's trace tests (which assert on the exact line sequence) fail at
  the `assert(#l == 0)` inside its `test` helper.

## 107: the line hook exists, its line numbers do not

`sethook(f, "l")` now fires an event per line change, for expressions as well
as statements, with the line as the second argument and one event per change
(`hook_lastline`, reset per call). db.lua advances into its trace tests but
still stops at `wrong trace!!`: for

    if
    math.sin(1)
    then a=1 else a=2 end

FIXED: the trace now matches PUC exactly (2,3,4,7 and 11,2,3,4,7,12 for the
probe). The rules that got there:
  - an IF statement is attributed to its CONDITION's line (PUC's first
    instruction is the condition), so no event for the bare `if`;
  - then/elseif/else bodies carry the keyword's line and are the only blocks
    that emit an event (op == 1), so a jump target is traced once;
  - a chunk's implicit RETURN sits on its last source line, which fires when
    the call returns;
  - installing a hook records the current line, so the caller's own line is
    not the first event.

## 108: activelines boundaries

`debug.getinfo(test, "SfL")` must satisfy `lastlinedefined == linedefined + 10`
for db.lua's `test` (19..29). Wua's lastlinedefined is one short in that case,
so the boundary assertions at db.lua:43 fail even though every trace test
passes. Next step: confirm the parser's P->endline survives a body whose last
statement is itself an `end`-terminated construct.

## 109: db.lua's remaining trace failure depends on the hook body

With the official `test` helper untouched, db.lua reports `wrong trace!!`; with
the helper's hook rewritten to use a fresh local name (`x` instead of a
shadowing `local l`) every trace test passes. So the lines are right and the
suspect is the shadowing local inside a running hook (a scope is opened while
`in_hook` is set, and the next traced line is attributed to the wrong scope).

## 110: binary chunks are refused, not executed

`load` treated ANY chunk whose first byte is 0x1b as a Wua dump blob and handed
back an executable stub, so `load("\27=1", "")` returned a function where PUC
returns a syntax error (literals.lua:125 walks every byte). Only the
`\x1bWuaDump` marker is a dump now; any other binary chunk returns
`nil, "attempt to load a binary chunk"`.

## 111: db.lua reaches the large-gap trace section

Definition-line, do-block and trailing-return attribution are now PUC-exact
(five probe shapes identical to lua54ref). db.lua's trace tests pass through
`for`, `repeat`, `while`, `if/else` and `do return end` and stop in the
"large gaps in source" case (a chunk with X/Y placeholders separated by runs
of ~1-1000 newlines), where an expected line 3 is reported as 2.

## 112: label lines are recorded, the duplicate check stays off

`break outside loop` now names the `break` token's own line (errors.lua:78's
checksyntax). Label definitions record their line and block id, but PUC's
"label 'A' already defined on line N" check cannot be enabled yet: P->blk does
not match PUC's visibility rules, and turning it on rejects legal programs
(goto.lua:77 reuses a name in a nested block). The record is in place; the
check is a no-op until the block identity is right.

## 113: activelines is a real table

`debug.getinfo(f, "L").activelines` was a contiguous span between linedefined
and lastlinedefined. It is now the set of lines that hold statements, collected
by walking the AST at parse time (nested function bodies excluded; an empty
body reports its own line; the closing 'end' is the implicit RETURN's line).
Verified identical to lua54ref on four shapes: vararg {1,2,3}, one-arg
{1,2,3}, empty {0}, if/return {1,2,4}.

The walker must NOT follow N_FORIN's e4: that slot holds an expression COUNT
cast to a pointer, and dereferencing it crashed the process. Only statement
containers are followed for the same reason.

## 114: file handles have a finalizer, but a tight loop exhausts the CRT

Handles carry a `__gc` that closes the stream, and it runs: 100 handles created
by `io.input()`, ONE `collectgarbage()` at top level, then 200 further opens all
succeed. What does not work is reclamation DURING a loop — a single
`for i=1,600 do local g = io.open(f) end` fails at open 510 (the CRT's handle
limit), and a nested loop that calls `collectgarbage()` after every group of
five still exhausts it. A `collectgarbage()` executed at top level after the
loop does reclaim.

So the finalizer pass works when a collection is triggered from top-level code
and not when it is triggered from a loop body, where every active scope is on
the GC root stack. That points at the root set (or the per-iteration scope
tables) rather than at the finalizer itself; it needs a proper look at what a
loop iteration keeps reachable. Recorded, not papered over.

## 115: _ENV may be any value; upvalues are still not modelled

`load(chunk, name, mode, env)` accepts ANY value for env now: a table becomes
the scope's lookup table, anything else becomes a `_ENV` local (so
`return _ENV` yields it and a global access raises "attempt to index a number
value"). The frame seeding used to keep _G unless the captured _ENV was a
table, so a non-table _ENV was silently ignored.

Remaining blocker in calls.lua: `debug.getupvalue(x, 2) == '_ENV'`. Wua models
a closure's upvalues as its defining environment, not as a list, so there is
nothing to enumerate in the order PUC reports.

## 116: label visibility is per entry chain; arithmetic errors still lack varinfo

A label is a duplicate only while its block is on the current entry chain, so
`::l1:: do ::l1:: end` is rejected while a sibling block may reuse the name
(goto.lua:17 vs :77). Block identity is a monotonic id (`P->blkid`) — not
`P->blk`, which is the nesting DEPTH and is decremented on exit, so siblings
share it. The id stack must be reset per function body and restored after;
without that, an inner function's blocks stay "visible" and goto.lua dies with
an access violation.

Call errors carry the call site's name again: "attempt to call a number value
(global 'bbbb')", "(local 't')", "(method 'f')".

Blocker in errors.lua:30: "attempt to perform arithmetic on a nil value
(field 'x')". Adding the same varinfo there CRASHES goto.lua — `pending_name`
can point at a value the arena has since reused, and the arithmetic path is
taken far more often than the call path. The name must be interned (or copied
into an L-owned buffer) at the point it is recorded, before the arithmetic
message can use it.

## 117: runtime errors name their operand and their metamethod

Arithmetic, index, unary and comparison errors now carry PUC's varinfo, taken
from the AST nodes the failing operation was evaluated from (`L->cur_left`,
`L->cur_right`) rather than from a saved name:

  attempt to perform arithmetic on a nil value (field 'x')
  attempt to index a string value (field 'x')
  attempt to call a table value (metamethod 'lt')

A metamethod that is present but not callable is reported as an attempt to call
it, not as "attempt to compare table with table" (errors.lua:30).

Open: `pending_name` is stale across a nested call, so an error inside a callee
can be labelled with the CALLER's variable ("attempt to call a nil value
(global 'pcall')" for `return a.bbbb(3)`). Clearing it on call entry fixes that
but breaks locals.lua:262, which needs the name to survive the call. The fix is
a per-frame pending name (store it with the frame, not in the interpreter).

## 118: a goto may not jump into the scope of a local

`goto l1; local aa; ::l1::` is a compile error naming the local, and the check
has to survive block boundaries: `do local bb; goto l1 end local aa ::l1::`
jumps out of one block and into another local's scope, so it is an error too.
That needs a list of locals that never rewinds (block exit restores the
per-scope local count, so index arithmetic across blocks is meaningless), and
the current block is the innermost ACTIVE id (`cur_blk`), not P->blkid — that
counter is monotonic, so a local declared after a `do` block would otherwise be
filed under the block that already closed.

Labels record their block the same way, which also fixes duplicate detection
after a nested block closes.

## 119: a goto is matched against the first label it can see

goto.lua:47 gotos l1 inside a `do` block, and l1 is defined three lines later in
the same block. The label at :77 (a sibling block, name reused) is matched
against the same goto, which then looks as if it jumped over a top-level local
declared in between, so the file is rejected with a bogus "jumps into the scope
of local 'a'".

The fix is to mark a goto resolved as soon as the label it can actually reach is
defined — i.e. compare the label's block id against the block chain the goto
recorded, not against the nesting depth (two sibling blocks share a depth). An
attempt to store that chain per goto and mark resolution there crashed with
STATUS_HEAP_CORRUPTION on the truncated-file/syntax-error path, before the
message was even formatted; that heap corruption is worth its own
investigation before this is retried.

## 120: the heap corruption was parallel arrays left behind by a function body

parse_funcbody swapped out P->label/gotol and their first companions for each
nested function, but not every parallel array (gline, gidx, gseq). After the
restore, P->cgoto described the OUTER capacity while those pointers still
pointed at the INNER arrays, so the next p_goto wrote past their end. It
surfaced much later and elsewhere: STATUS_HEAP_CORRUPTION inside an unrelated
realloc, non-deterministically, which is why earlier attempts at this item
"crashed for no reason". Rule: every parallel array is swapped or none is.

Label rules that followed from goto.lua:

- a goto binds to the FIRST label it can see, so a visible label resolves it
  immediately instead of leaving it for a later sibling with the same name;
- a label that closes its block (`::l1:: end`) may be jumped to over a local
  declaration -- the local is already dead there (goto.lua:71);
- `until` is not a clean block end: its condition still sees the body's locals,
  so `repeat ... local xuxu ::cont:: until xuxu < x` is an error (goto.lua:35);
- the block-end test needs the token AFTER the label, so it is computed after
  the closing '::' is consumed, not while the parser still sits on the name.

## 121: upvalues are discovered at parse time

Wua resolves names through an environment chain at run time, so a closure had
no upvalue list to report. The parser now keeps a SCOPED local stack (pushed per
declaration, popped when its block closes -- the goto analysis deliberately uses
a different list that never rewinds) and classifies every name reference as it
is parsed: bound here (nothing), bound by an enclosing function (an upvalue of
this function and of every function in between, as PUC propagates), or unbound
(a global, reached through _ENV, which is an upvalue too). The order is first
use, which is the order Lua reports.

debug.getupvalue/setupvalue read that list; debug.upvalueid gives one identity
per (scope, name), which in this model is exactly one cell per variable, so two
closures sharing a variable compare equal and a different variable does not.
debug.upvaluejoin stays a stub: it would need real cells, and pretending
otherwise would be a lie.

A chunk's single upvalue is _ENV (locals.lua:75), and the _ENV value an env
holds is the env's own table when the scope was built for a table (locals.lua:82).

## 122: upvalue identity is per declaration, but Lua's is per activation

A closure that captures a block local gets a fresh cell each time the block
runs, so `goto.lua`'s loop around `::l1:: local b` produces closures that share
'b' within one pass and not across passes (goto.lua:198-206). Wua's identity is
(chunk, declaration), which is right for a local declared once and wrong for one
declared repeatedly.

Closing this needs declaration ids at run time: an env entry would carry the
declaration it came from, and the cell would be (env activation, declaration).
The parser already assigns the ids (`P->ndecl`, carried on every function's
updecl array); what is missing is the same id on N_LOCAL when the scope is
created, and an env that is genuinely fresh per block activation.

## 123: declaration ids now reach the runtime

Every `local` statement carries the declaration ids the parser assigned, and the
scope that executes it records name -> declaration in `env->decls`. That is the
missing half of item 122: a closure can now ask which declaration it captured,
not just which name.

It does not close item 122 yet. goto.lua:203 still fails because re-running
`local b` inside the block the `goto` loops back into does not give a fresh
activation: the shadow scope is only created when the name is already present
with a NON-nil value, and `local b` with no initialiser stores the nil marker,
so the declaration reuses the previous scope and both passes share one cell.
Making the nil marker count as a clash is semantically right but was measured
here and did not move the test, so it was reverted rather than kept for looks.

Note on measurement noise: constructs.lua once returned 1 at 78s and then
passed at 111-129s on both the old and new binaries. That file is heavy and its
runtime swings; a single failing run is not evidence, two runs are needed.

## 124: activelines counts a function definition at its closing line

`debug.getinfo(f,"L").activelines` was missing the line of a nested function
definition: a definition statement is active on the line its body CLOSES, which
is where Lua reports it, not on the line it starts. A three-line function
declared inside another reported {5,6} where Lua reports {4,5,6}.

Still open in db.lua:25: a statement whose expression spans lines
(`a = b[1]` / `+` / `b[1]`) traces 2,2 in Wua where Lua traces 2,3 -- the ADD
instruction carries the operator's line. Firing a line event from N_BINOP when
its line differs was implemented and measured: it did not move db.lua and it
adds events elsewhere, so it was reverted rather than kept.

## 125: files.lua runs to 220; the wall is a handle closed too early

`f` opened at files.lua:208 is already "file (closed)" by :220. Nothing between
those lines closes it, a live handle survives a forced collectgarbage (checked),
plain open/write/close works, and a `<close>` variable inside a `do` block does
NOT close a later handle opened outside it -- all three were tested and all
three are fine, so the cause is still unidentified. Do not guess at it: bisect
files.lua between :200 and :208 with handle types printed.

Second divergence found on the way: closing an already-closed file returns true
in Wua where Lua raises "attempt to use a closed file".

## 126: a closed handle must forget its FILE*, and a live table must not be finalized

Two distinct bugs sat behind "files.lua:220 sees a closed handle".

1. An explicit close left the FILE* in the table. The C runtime recycles a freed
   FILE*, so when a later table was finalized its stale pointer closed whatever
   the runtime had just handed out. Instrumenting f_gc/f_close showed five
   different tables all closing one address (0x...d4d0) while a fresh open had
   just been given that same address. i_close now zeroes `f`.

2. Still open: the table opened at files.lua:208 is closed by __gc while the
   local that holds it is alive. The GC stamped it unreachable, so this is a
   reachability bug in the mark phase, not an io bug -- the same defect that
   would let any metatabled table be finalized early.
Tried and rejected: delaying every finalizer by one epoch (Lua's "free for a
full cycle" rule) so a mid-statement temporary cannot be finalized. It moved
files.lua BACKWARDS, 220 -> 116: the earlier part of the file depends on
`collectgarbage()` closing handles in the same call, which is what PUC's
fullgc does. So the reachability bug has to be fixed in the mark phase (make
the temporaries visible to the collector), not by reshaping the finalizer.
Measured since: the live handle from :208 is finalized during the statement on
line 215 (the 1000-write loop), and a table whose __gc is not callable is
finalized again on the next cycle (gc_done is only set when a handler runs).
So the missing piece is a ROOT: at that boundary the collector does not see the
local that holds the handle. Dump the root set (globals, envst[], stk[], va[])
at that boundary and diff it against the scope chain the evaluator is using.

## 127: coroutine.close does not unwind the coroutine

`coroutine.close(co)` marks the coroutine dead without running its pending
to-be-closed variables: a `<close>` handler inside a suspended coroutine never
runs (`CLOSING` is printed by lua54ref, never by Wua). coroutine.lua:160-174
depends on it, because the handler closes the coroutine from inside itself and
that must come back as false + "cannot close a running coroutine".

What did change: that branch now RETURNS false plus the message instead of
raising. Only the main-thread case raises.

## 128: a block leaked its own scope, every time it ran

N_BLOCK pushed its scope and then captured the stack base, so unwinding popped
only down to the scope itself -- the block's env stayed on the stack for the
rest of the run. envtop reached 787 during files.lua, and every one of those
envs was a GC root. Take the base first (this is also what the unwinding code
below always assumed).

It does NOT explain item 126: with the leak fixed the handle at :208 is still
finalized while its local is alive, so the missing root is elsewhere.

## 129: big.lua's nil `assert` is a yield-through-__index problem, not a load bug

big.lua:22 loads a 1.7 MB chunk with `env = {assert = assert, ...}`, then empties
env (:26) and gives it `__index = function(t,n) coroutine.yield('g'); return
_G[n] end` (:29), and resumes the same function through coroutine.wrap (:35).
The chunk then dies with "attempt to call a nil value (global 'assert')" at its
line 3.

Ruled out: the load path. The same shape -- semicolon-separated, 263144 entries,
1.73 MB source, custom env with only assert/string -- loads and runs correctly
here (probe: len 1730960, run true 0). So the source size, the env argument and
the table literal are all fine.

That leaves the environment. Two defects, both now fixed:

1. `load(s, nil, nil, env)` did not make the chunk's `_ENV` the very table given
   -- inside the chunk `_ENV == env` was FALSE (lua54ref: true), so the chunk's
   unresolved names read the wrapper the loader built instead of env, and the
   metatable set on env afterwards never applied.
2. A chunk with its own `_ENV` resolved names with a RAW table get/set, so
   `__index`/`__newindex` on that table were never called (and so could never
   yield).

After the fix `_ENV == env` holds, a global read through `__index` yields and
resumes with the metamethod's return value, and big.lua advances from chunk line
3 to chunk line 47. A non-table `_ENV` (`load(s, nil, nil, 123)`, calls.lua:359)
still behaves as before: it is carried as the scope's _ENV entry.

## 130: a caught error left the callee's chunk installed

`pcall`/`xpcall` restored depth, nframes and pending_name, but not the chunk
name and line a diagnostic is built from. After one caught error from a loaded
chunk, every later message was attributed to that chunk: a nil-field access in
the HOST file reported `[string "return UNDEF[1]"]:7` instead of `n4.lua:7`.
All three catch points (`luaB_pcall`, `luaB_xpcall`, `wb_lv_pcall`) now save and
restore `chunkname`/`curline`.

Related, same pass: an index error names the BASE expression. `t.x` with a nil
`t` is `(local 't')`, `t.a.b` is `(field 'a')` -- it used to name the access or
nothing at all. Fixing that is what makes big.lua's `global 'X'` check pass.

## 131: the suite has a real harness, and Wua can now run it

`all.lua` starts with `#!../lua`; a file whose first byte is '#' has a shebang
line and Lua skips it (luaL_loadfilex). Wua took the '#' for an operator and
never got past line 1, which is why every measurement so far was a per-file
sweep. With the shebang skipped (both in `wb_lv_run` and in `loadfile`),
`all.lua` runs: it prints the seed, the package.path and then walks the files in
order, inside a coroutine, with its own `_soft`/`_port` switches.

Run it with `_port = true` (scratch `wua/run_all.lua`, driven by `wua/all.sh`):
that skips main.lua's body, which tests a stand-alone interpreter -- it spawns
arg[0] and checks exit statuses -- not the language. Everything else runs.

This is the metric that matters from here: files run one at a time can fail for
reasons the harness does not have (big.lua yields at its own top level and fails
identically under lua54ref; it is now at parity standalone).

Also fixed in the same pass: `loadfile` set the chunk's `src` from the restored
`L->chunkname` (the CALLER's name), and `error("...")` prefixed messages with
the raw `@file` marker instead of `file`.

## 132: weak values clear before the finalizers, weak keys after

Compiler of gc.lua:305-317, measured with a print at both points:

    OUTSIDE (line 311): t=table  C.key=table
    IN the __gc:        t=nil    C.key=nil  next(C1)=table     <- lua54ref
    IN the __gc:        t=nil    C.key=table next(C1)=table    <- Wua

So for the SAME object Lua drops the __mode='v' entry and keeps the __mode='k'
one. One pass in either order gets one of the two wrong (clearing everything
first failed gc.lua:314; clearing keys last failed 313). The collector now
clears weak VALUES before the finalizers and weak KEYS after them.

Still open: our weak-VALUE pass does not drop that entry, i.e. the object is
still marked live at that moment. next(C1) is already correct, so the remaining
difference is in what the mark phase considers reachable -- not in the clearing
order.

## 133: harness context is a different, harder test -- and it disagrees with the sweep

A per-file harness run (scratch `wua/harness_each.lua`: same order, same
`_soft`/`_port`, `loadfile` + pcall per file, one interpreter) gives different
answers from the standalone sweep:

    strings, literals, tpack, attrib (ret=27), pm, utf8, api, events (ret=12),
    vararg                                          PASS
    gc.lua:313, db.lua:25, calls.lua:356, gengc.lua:122,
    locals.lua:574                                  FAIL
    closure.lua                                     HANGS

`gengc.lua` and `locals.lua` PASS standalone and fail here, and `calls.lua`
reaches 403 standalone but stops at 356 here. The failures may cascade (a file
that aborts leaves globals, hooks and error objects behind), so this cannot yet
be read as five independent defects -- but it does mean the standalone sweep has
been over-reporting passes.

`closure.lua` hangs in this context. Its weak-table wait loop is NOT the cause:
`local x = {[1] = {}}; setmetatable(x, {__mode='kv'}); while x[1] do ... end`
ends after 196 iterations here (the reference keeps the entry far longer and the
real file still finishes), so the wait loop terminates in Wua. The hang is later
in the file.

Also: `print` did not flush, so a harness log stayed empty until the process
exited -- which is why the first two attempts to read this run showed nothing.

## 134: finalizers ran before the weak clears -- twice, in two blocks

The collector ended up with TWO finalizer loops: the original one, and the one
added when weak values were moved ahead of the finalizers. The first one ran
first and set `gc_done`, so the second never ran, and the ordering fix had no
effect at all. With the duplicate removed, a __gc sees the weak table already
cleared, exactly as lua54ref does:

    __mode='v' table + a finalizable table holding the same object
    lua54ref: in __gc C.key == nil     Wua before: table     after: nil

gc.lua goes from :313 to :337 (the ephemeron section).

Measured and REJECTED in the same pass: an ephemeron fixpoint (weak-key values
marked only when the key is reachable, iterated to a fixpoint). It broke more
than it fixed -- gc.lua 337 -> 293, gengc.lua:122, and closure.lua hung past 90 s
-- so it was reverted rather than tuned. The remaining ephemeron gap (gc.lua:337,
`next(a) == nil` after the 100-link chain dies) needs the fixpoint plus correct
handling of the keys that are only reachable through a value that itself needs
the fixpoint.

## 135: a reader that raises must fail the load, not raise out of it

calls.lua:356 is `cannotload("hhi", load(function () error("hhi") end))`, and
`cannotload` asserts the call RETURNED `nil, msg` -- PUC runs the reader under
its own protection. Wua lets the reader's error propagate: the message reaches
the enclosing pcall and the assert sees a raised error instead of nil+msg.

A first attempt (returning `nil, msg` when `L->has_err` was set after the loop)
hung: the raise longjmps past the loop, so the flag is not the mechanism. Fixed
properly by pushing a catch around the whole reader loop and restoring depth,
eval_depth, nframes, envtop, chunkname and curline when it fires. Measured:

    load(function() error("hhi") end)  ->  nil, "lr2.lua:1: hhi"

calls.lua moves past :356. (Wua prefixes the position, which PUC does not; the
suite only looks for the message.)

## 136: ephemerons, and a finalizable object's metatable

Three changes, each measured against lua54ref:

1. Weak-key tables are ephemerons. Marking their values unconditionally made
   every entry in a chain immortal. The propagation now marks a weak-key value
   only when its key is already reachable, and the whole pass repeats until it
   stops finding objects. gc.lua goes from :337 (the ephemeron section's first
   assert) to :449.

2. Functions carry a mark generation. They are arena-allocated and never freed,
   so a weak table could never release one -- and gc.lua:438-443 stores a `__gc`
   in a `__mode='v'` table expecting exactly that. `wb_lv_func` gained `gcgen`,
   gcmark stamps it, gc_dead_this_cycle reads it. The probe that used to print
   `RAN` (the finalizer that must never run, because it calls os.exit(1)) now
   prints nothing, like the reference.

3. A finalizable object's METATABLE is marked before weak entries are cleared,
   the object's contents are not. That is what lets a `__gc` stored inside a
   weak table reachable only through that metatable be swept, while a value the
   dying object merely held stays dead -- gc.lua needs both at once, at :438 and
   at :305-313. Marking the object's contents made :313 fail again; marking only
   the metatable satisfies both.

Still open: gc.lua:449 -- `next(getmetatable(o).x) == nil` inside a finalizer,
where x is `__mode='kv'`. That entry is only removable by the KEY pass, which
runs after the finalizers, while keeping it is what :314 wants. So the
distinction is not ordering: it is whether the weak table is reached through the
dying object's own metatable.

## 137: a both-weak table drops an entry when either side is garbage

Item 136 left gc.lua:449 open with the note that it needs the KEY pass before the
finalizers while :314 needs it after. The resolution is not ordering: a table
that is weak on BOTH sides is swept when EITHER side is garbage, and that sweep
belongs with the early (value) pass. A pure weak-KEY table keeps its key into
the finalizer. Two lines, no reordering: gc.lua :449 -> :463.

## 138: collectgarbage("count") cannot see strings

gc.lua:463-466 asserts the count grows by 8 MB when two 4 MB long strings are
stored in a table. Measured:

    m = 60, after 8 MB of keys: 64   (delta 4)   lua54ref: 21 -> 8213
    after a collect:            64              lua54ref: 4117

Count is built from live TABLE bytes plus everything allocated since the last
cycle, so a long string contributes nothing. Reporting it needs per-string
liveness (a generation per long string), which the value representation does not
carry -- `const char *` plus length, no header, and C string literals flow
through the same code path, so writing a header in front of every string is not
safe. Left as a documented divergence with the measurement.

## 139: a C closure has an upvalue id

closure.lua:262 asks for `debug.upvalueid(string.gmatch("x","x"), 1)`. Wua
answered nil for every C function: the guard rejected anything that was not a
Lua function before the C case could be considered (getinfo reported nups = 0
for them as well). A C closure's one upvalue is now identified by its state
pointer. closure.lua moves from 262 to 266, where `debug.upvaluejoin` would need
real per-activation upvalue cells -- item 122, still open.

## 140: a table that cannot grow raises instead of writing through NULL

heavy.lua fills a table until the allocator gives up (`a[i] = i` to math.huge,
and the same with string.pack keys). `tgrow` handed the arena's NULL back as
the new slot array and the next insert wrote into it: an access violation,
exit 3221225477, no Lua error, nothing to catch.

tgrow now reports failure, both callers raise "not enough memory", and the slot
count is capped (2^27) so the byte arithmetic cannot wrap. Measured:

    local a={} pcall(function() for i=1,math.huge do a[i]=i end end)
    before: 3221225477 at ~16 M entries
    after:  "tm.lua:1: not enough memory", len = 23 656 097, rc 0

## 141: the arena raises when it cannot allocate

Item 140 taught the table's slot array to fail politely, but the arena itself
still returned NULL to every other caller -- interning a string, a closure's
environment, a slab. heavy.lua's earlier sections fill gigabytes with interned
strings, so the crash simply moved: still 139, now at 22 M entries.

wb_lv_arena_alloc now raises "not enough memory" at the point of failure, before
returning, so the longjmp unwinds through whatever pcall the program has.

heavy.lua: FAIL(139, timeout kill at 57 s) -> PASS, exit 0, 60 s,
"expected error: heavy.lua:151: not enough memory", size 23 664 966.

## 142: the finalizer pass must run AFTER the mark has stamped its objects

The separation of finalizable objects (item 136) read `t->gcgen == gc_epoch` to
decide "is this reachable?", but gcadd only QUEUES a table -- the propagation
loop is what stamps gcgen, and the separation ran before it. Every object was
therefore "unreachable" at that moment, including ones in a global.

Consequence: io.output(filename) set __wua_stdout to a handle that the next
cycle finalized mid-loop. The FILE* closed, io.type said "close" from iteration
~350 on, and every later io.write went to stdout. verybig.lua builds its 1 MB
program that way, so dofile parsed a truncated file and the sweep reported
verybig FAIL(1) with the program text on the terminal.

Fixed by making it two passes: mark from the roots first, then separate. Measured
after: 2000 io.write calls -> 30 577 bytes in the file and nothing on stdout;
verybig.lua PASS ("testing large programs (>64k) ... OK").

## 143: a message that points into L->err must be copied before the clear

loadfile's syntax-error message came back as NUL followed by everything from the
second byte on ("\0" .. "1.lua:1: unexpected symbol near '='"). The value held a
raw pointer into L->err, and the very next line cleared that buffer.

Two related fixes in the same path:

  - cfn_loadfile interns the message BEFORE `L->err[0] = 0`.
  - cfn_dofile raises the loadfile text with wb_lv_error_value instead of
    wb_lv_error("%s", ...), which prefixed the caller's position:
    "e3.lua:2: e1.lua:1: unexpected symbol near '='" where lua54ref prints
    only "e1.lua:1: unexpected symbol near '='".
  - wb_lv_format_err copies with memmove: its destination is usually the same
    buffer its argument points into, and snprintf("%s", msg + 1) onto itself is
    undefined.

Measured: `local f, e = loadfile("e1.lua")` -> len 36, "e1.lua:1: unexpected
symbol near '='", identical to lua54ref; `pcall(dofile, "e1.lua")` -> false,
same text.

## 144: the tally, and a corpus that had lost a file

Sweep with the current engine over the 31 runnable files of lua-5.4.8-tests
(all.lua and main.lua are the drivers and are skipped):

    PASS 21 / 31
    FAIL  big calls closure coroutine cstack db errors files gc goto

heavy.lua is now PASS (it was FAIL(139), a timeout kill, before items 140-141).
verybig.lua is PASS once more: item 142 had broken it by finalizing io.output's
handle.

big.lua is NOT a Wua gap: lua54ref fails it identically --
"big.lua:56: attempt to yield from outside a coroutine", rc 1, same line. It is
counted as a fail because the file fails, not because the engine diverges.

Corpus repair: big.lua had been deleted from the scratch corpus by an earlier
probe that reused the name and removed it afterwards, so two sweeps silently ran
31 files with big missing instead of 32. Restored from lua-tests.tgz; the driver
now covers 33 .lua files, 31 of them runnable.

## 145: coroutine.close resumes the fiber so its <close> handlers run

Item 127 said close marked the fiber dead without unwinding, so a suspended
`local x <close>` was never closed. close now RESUMES the suspended fiber with a
`closing` flag: cfn_yield sees it and raises the close marker, which unwinds every
enclosing scope, so each __close runs; coro_entry recognises the marker as a
clean death rather than an error.

Verified against lua54ref, one probe per rule:

    suspended fiber with <close>          CLOSING runs, close -> true   (same)
    body died raising 100                 close -> false, 100, a second
                                          close -> true                 (same)
    __close handler sees err == nil on a  clean close                   (same)
    closing the running coroutine        RAISES "running coroutine"     (same)

Two details that took measurement:

  - The marker is a STRING. An integer marker was converted to WB_LV_NUM on its
    way through a frame and lost its exact value, so the handler received the
    marker as "the error" and coroutine.lua:191 (`assert(err == nil)`) failed.
  - The "this is not an error" substitution lives in env_run_close, not in the
    caller: the handler is reached through more than one unwind path and only
    that one sees them all.
  - A coroutine that died raising keeps its error for close(), which clears it:
    coroutine.lua:184 wants (false, 100) after the resume already reported it,
    and :186 then wants true. co_save() copies the RESUMER's flags over the
    coroutine's, so the error has to be put back after it.

Still open, both in the same place -- a __close handler that RAISES during a
close-unwind must become the value close() reports, and the marker must not
shadow it. coroutine.lua:173 (a handler that closes its own coroutine) and
cstack.lua:108 (a 1000-deep chain of closes that must hit "C stack overflow").
Attempted and reverted: saving the MAIN thread's interpreter state around the
switch, which made locals.lua die of a stack overflow.

## 146: a __close that raises is the value close() reports

The unwind marker kept propagating through the same error slot, so a handler
that raised during a close-unwind had its error overwritten by the marker:
close() reported success. The handler's error is now recorded separately
(L->has_close_err / close_errv) while the unwind is a close-unwind, and
cfn_close reports it and clears it.

coroutine.lua: 173 -> 218. The rules this passes, each verified against lua54ref:

    handler raises            close -> false, that error        (:173, :205)
    body died raising 100     close -> false, 100; again -> true (:184, :186)
    clean close               handler sees err == nil            (:191)
    two handlers, both raise  the LAST error is the one reported  (:217)
    after a close             no error left                       (:220)

Stopped at :218, and it is NOT a coroutine bug: `local x <close>` declared after
the closure that writes `x` shadows the outer `x` at runtime, because a closure
here resolves names when it RUNS against its captured env table instead of
binding the declaration that was visible where it was CREATED. Measured:

    local x = 0
    local co = coroutine.create(function()
      local y <close> = func2close(function() x = 200; error(200) end)
      local x <close> = ...                      -- declared later, same block
    end)
    close -> false, 200      both agree
    x after close            0 (lua54ref: 200)

That is item 122 (a cell per declaration, not per name) showing up through a
different door.

## 147: a chain-wide shadow check was tried and rejected

Item 146's :218 comes from `local x` in a function body shadowing an outer `x` in
the SAME env table the body already had, so a closure created earlier saw the new
variable. Making the redeclaration check walk the whole visible env chain (so the
statement opens a child scope) is the obvious fix. Measured, and reverted:

    coroutine.lua   :218 (right) -> :217 (the two-handler case broke)
    closure.lua     further, then "attempt to perform arithmetic on a table
                    value (local 'x')" -- a shadowed name became a cell table
    calls.lua :403, goto.lua :203  unchanged

So the child-scope trick alone is not enough: the write path resolves the name to
whatever the nearest env holds, cells included. The real fix is still item 122 --
a closure binds the DECLARATION visible where it was created, not the name it
finds when it runs -- and the measurement says any partial version has to touch
the read/write path together with the scope structure, not just the scope.

## 148: indexing a value that HAS a metatable yields nil, and tail calls name their callee

Two fixes in the error/naming path, both measured against lua54ref:

1. wb_lv_index consulted __index for a string (the string library) and then, if
   the key was missing, fell through to "attempt to index a string value". A
   value that HAS a metatable indexes to nil; only a value with no metatable at
   all is an index error. `("abc").x` was an error where Lua gives nil, so
   `('_ENV').x + 1` failed at the wrong step:

       before: :1: attempt to index a string value
       after:  :1: attempt to perform arithmetic on a nil value (field 'x')
       lua54ref: identical

2. A tail call never recorded which variable it was calling, so the message
   borrowed the name from the enclosing call. Inside pcall every nil call read
   "(global 'pcall')" -- which is where the `pcall`-is-nil noise in the earlier
   gc.lua trace came from, not from a lost global. wb_lv_eval_multi_tail now
   names the callee like the normal call path does:

       "local a={}; return a.bbbb(3)"  -> (field 'bbbb')   [was (global 'pcall')]
       "aaa={}; ... return aaa:bbbb(3)" -> (method 'bbbb')  [was (global 'pcall')]

   The line in those two messages is still 0 where Lua says 1: the tail call is
   executed by the caller's loop, which has already reset curline. Separate
   defect, still open.

Rejected in the same stretch: marking each closure's body scope so name errors
could say "upvalue" instead of "local". A closure SNAPSHOTS the scopes it
captures, so the outer variable ends up inside a scope owned by the closure --
the marker says "local" anyway, and it made `aaa.bbb:ddd(9)` report
"upvalue 'aaa'". errors.lua mismatches 22 -> 23; reverted.

## 149: line events come from statements, not from every subexpression

The line hook fired from eval(), i.e. once per AST node, and deduplicated by line.
PUC fires per VM instruction whose line differs, which is closer to "each
statement that starts a new line". Firing from exec() alone was measured:

    db.lua:25 "wrong trace!!"  ->  db.lua:28 `assert(#l == 0)`
    two trace cases that used to mismatch now match, e.g.
      chunk "if / math.sin(1) / then a=1 else a=2 end"  {2,3,4,7} -> 2,3,4,7
    green set 18/18 unchanged (locals, events, tracegc all still pass)

:28 means the expected list was not exhausted: we now emit the right VALUES but
one fewer event, because a block's closing `end` line is only reported when the
block is a jump target (e->op == 1). That last line is the next thing to model.

## 150: an if reports the line of its closing 'end'

Item 149 left db.lua:28 short by exactly one event: after the taken branch, PUC's
next instruction is at the closing `end`, and its line hook reports that line. The
if node now carries the `end` token's line and fires it after the branch (and
after an else / elseif branch).

    chunk "if / math.sin(1) / then a=1 / else a=2 / end"   -> 2,3,4,7
    lua54ref                                                -> 2,3,4,7

db.lua still stops at :28, now for the LOOP traces, which have their own model:

    repeat ... until   expected 1,3,4,3,4   -- we emit fewer (leftover 2)
    while a<=3 do      expected 3,3,4 or 3,4 -- we report the body line where PUC
                       reports the loop line, and one extra event at entry

So the next piece is loop line events, not ifs. (A probe that printed every
mismatch produced 151 KB of output; cap per-case printing.)

## 151: loop line events -- the condition line per test, and the closing 'end'

Moving the hook to statements (item 149) removed the events the loop conditions
used to get for free. Measured against lua54ref, both loops now agree exactly:

    repeat a=a+1 until a==3    lua54ref 1,3,4,3,4          wua 1,3,4,3,4
    while a<=3 do a=a+1 end    lua54ref 1,2,3,4,3,4,3,4,3,5  wua identical
    for i=1,3                  already identical
    for i,v in ipairs          already identical

Two rules: a while reports its CONDITION line on every test (including the one
that fails), and both loops report the closing `end` line on exit. The while node
carries the end token's line now, and repeat fires the until-condition's line each
pass.

db.lua still fails, and not on loops any more: the remaining mismatch is a
MULTI-LINE expression (`a = b[1] <newline> + <newline> b[1]`), where PUC emits a
line event for each continuation line of one statement and we emit the statement's
single start line. That is expression-continuation modelling, a separate piece of
work from loop/if lines.

## 152: a reloaded dump starts with nil upvalues

Wua's string.dump/load("b") round trip is an in-process copy of the closure
struct, and the copy kept pointing at the ORIGINAL closure's scopes. So a dumped
function still read the variables it had captured:

    local a, b = 20, 30
    local x = load(string.dump(function (x) ... return a end), "", "b", nil)
    x()        wua: 20        lua54ref: nil

A reloaded function starts with every upvalue nil (PUC's undump does), so the copy
now drops its defining scope. calls.lua: 403 -> 405.

:405 sets an upvalue through debug.setupvalue and calls the function again, which
needs a real upvalue CELL to write into -- item 122 again. The name lookup that
:404 exercises (`setupvalue(x,1,...)` returns "a") does work, so the upvalue
NAMES survive the copy even though debug.getupvalue on the copy prints nil for
them.

## 153: "pattern too complex", and a coroutine chain PUC cannot close

The matcher recursed without a limit, so `string.find("aaa", "(%1)")` and the
recursive-gsub cases in cstack.lua ran until the C stack died instead of raising.
PUC stops at a depth of 200 and reports "pattern too complex":

    string.find("aaa", "(%1)")   -> "pattern too complex"     (was: stack death)
    string.gsub("abc", "b", "X") -> "aXc", 1                  (unchanged)

The depth counter must be RESET at every top-level entry: an error longjmps out of
the matcher without decrementing, so the leak tripped the limit on the next plain
gsub (`gsub("abc","b","X")` raised "pattern too complex"). pm.lua and strings.lua
both caught that; cstack.lua's pattern section now passes and the file moves from
:17 to :108.

:108 is a DIVERGENCE to record, not a defect to fix. It builds a 1000-deep chain
of coroutines, each with a <close> that closes the previous one, and asserts that
closing the outermost fails with "C stack overflow" -- because PUC recurses on the
C stack. Measured:

    lua54ref: close -> false, error text (the C stack overflow)
    wua:      close -> true, nil, all 1000 __close handlers ran

Wua's coroutines are OS fibers, so the chain simply does not recurse on the C
stack. Making the file pass would mean adding an artificial depth limit to a path
that works; that is not parity, it is copying a limitation. Left as divergent.

## 154: state after the hook and matcher work, with the ground truth for db.lua

Sweep on the current engine: PASS 21 / 31. Fails, with the line each file stops at:

    big        :56   PUC-identical (attempt to yield from outside a coroutine)
    calls      :405  needs an upvalue cell for debug.setupvalue  (item 122)
    closure    :266  needs upvaluejoin cells                    (item 122)
    coroutine  :218  closure created before a shadowing `local` (item 122)
    cstack     :108  DIVERGENT: our fibers close a 1000-chain PUC cannot (item 153)
    db         :25   expression-continuation line events        (below)
    errors     :30   error-message wording (upvalue vs local, and 2 stale names)
    files      :220  mark-phase root omission                    (item 126)
    gc         :463  count cannot see strings                    (item 138)
    goto       :203  cells per declaration                       (item 122)

db.lua's `test` function refused every instrumentation I tried (a print at its top
never fired), so I reproduced its chunk by hand instead. The exact case is i=j=1:

    local s = [[
     local b = {10}
     a = b[1] X + Y b[1]
     b = 4
    ]]                        with X = Y = "\n"

    lua54ref: 1,3,4,3,4,5      wua: 1,2,5,6

So the reference reports the statement's start line 3, the continuation line 4,
then 3 and 4 again (the second operand) -- one event per line the VM crosses. We
report the `local` line twice-ish and then the assignment at its LAST line (5).
Two things to fix, in this order:

  1. the assignment statement's reported line is its last line, not its first;
  2. sub-expressions on a different line from their statement must fire too.

Both are in the statement/expression hook path; the ground truth above is what to
test against.

## 155: db.lua CAN be instrumented -- on the same line -- and io.lines drops lines

Every attempt to print from db.lua's test() "failed" for a reason nobody would guess
from the output: db.lua asserts its OWN line numbers (`local function test` must be
on line 19, and further sections check activelines against fixed lines). Inserting a
line anywhere breaks the file before any test runs, so the instrumentation looked
dead. Appending the print to an EXISTING line keeps the count and works:

    -  collectgarbage()   -- avoid gc during trace
    +  io.write("TESTCALL len=", #l, " s=", (string.gsub(s,"\n","\\n"))) collectgarbage()

That yields all 266 chunk strings db.lua traces. Feeding them to both engines:

    266 chunks extracted
    89  traced by wua before its loop stopped
    0   mismatches among those 89  -- our line model == lua54ref on every chunk we
                                      actually reached

So the line-hook model is not broadly wrong; the discrepancies are in the chunks we
never reached. And they are not reached because of a separate defect, measured with
a two-line probe:

    file: 223643 bytes, 266 lines
    lua54ref io.lines: 266 lines   wua io.lines: 235 lines

wua's line reader loses 31 lines of a 218 KB text file. That is the next thing to
fix -- it also explains why the earlier trace comparisons kept disagreeing on
"the same" chunk: the chunks after ~89 were being read from mangled input.

## 156: io.lines reads whole lines now; the dbchunks count is still unexplained

`iter_lines_call` used `fgets(buf, 4096)`, so a line longer than 4095 bytes came
back as several fragments, each reported as its own line, each cut mid-text.
`io.read("l")` had always grown its buffer; `io.lines` had not. It now reads with
fgetc into a growing buffer and strips the newline (and a text-mode \r).

Verified against lua54ref on synthetic input with 3000/5000/12000/20000-byte lines:

    wua87: 2 2 2 2 2 12000 20000 60000 100000 2 2 2
    ref  : 2 2 2 2 2 12000 20000 60000 100000 2 2 2      identical

Still open, with numbers, and I do not have an explanation yet: the 266-line
dbchunks.txt (223643 bytes, 265 newlines, no NUL or control bytes) reads back as
234 lines with maxlen 2590, where lua54ref reads 266 with maxlen 4076. The reader
itself handles 100 KB lines, so this is NOT line length -- something about THIS
file stops the iterator early. Next step: bisect the file (first N lines) to find
the byte that ends it.

## 157: a generic-for lost its iterator to the collector

`for l in io.lines(path)` read 235 of a 266-line file; calling the SAME iterator by
hand read all 266. The iterator triple (f, s, ctrl) lived in C locals, which the
collector cannot see, so the first statement boundary inside the body collected the
iterators TABLE -- io.lines' table carries __gc, so the file was closed and the loop
ended early. The triple is now kept in the loop's own scope table, which is a root
while the loop runs, and the control is refreshed each iteration.

Measured after:

    for l in io.lines(266-line file)   for-in 235 -> 266   (lua54ref: 266)
    for w in string.gmatch(400KB)      identical to lua54ref

That is a general defect, not an io one: any generic-for over an iterator that
allocates could lose it mid-loop.

Also fixed in the same pass, though it did NOT move files.lua: <close> values of an
OPEN scope are now marked. They were not roots, so a value waiting to be closed
could be finalized while the scope still held it -- which is the shape of
files.lua:220. That file still stops at :220, so the cause there is elsewhere.

## 158: the line-hook model is exact over db.lua's whole corpus

With io.lines fixed (item 156) the 266 chunk strings db.lua traces can finally be
replayed. Both engines, same input, same harness:

    266 chunks compared, 266 identical, 0 mismatches

So our line events are not approximately right, they are right for every case
db.lua exercises. db.lua still stops at :25, which means its failure is in the
HARNESS around the trace -- most likely events fired for the host function's own
lines while the chunk runs -- not in the trace model. That is the next thing to
look at, and it is now bounded: the model itself is proven.

## 159: hook line state is per frame -- two of the three pieces

PUC tracks the line it last reported PER FRAME; Wua kept one global. Two
consequences, both measured with the canonical harness shape
(`debug.sethook(f,"l"); load(s)(); debug.sethook()` on one line):

  - returning from the chunk re-reported the CALLER's line, so the recorder got
    an extra entry after the chunk finished (probe: 2,3,4,5 + a duplicate);
  - entering a frame whose first line equalled the previous frame's last line
    swallowed that first event.

Fixed: the call site's line is captured on entry and restored on return, and a new
frame resets the last-reported line. The probe now matches lua54ref exactly
(2,3,4,5, twice through a loop), and the 266-chunk replay is still identical.

db.lua STILL stops at :25, and I could not close it. The evidence, both facts
measured with the same engine:

  - replaying each of db.lua's 266 chunk strings in isolation: identical to lua54ref;
  - inside db.lua's own test(): the same chunk reports 2 where the reference wants 3
    (`     local b = {10}` / `     a = b[1] <nl> + <nl> b[1]` / `     b = 4`).

So something in the harness context changes the first event of a chunk that is
provably right on its own. Not yet identified -- and stated as such rather than
guessed at. Green set 18/18 throughout.

## 160: CORRECTION -- an assignment reports the LAST operand's line, not its first

Item 154 said db.lua's mismatch was that "the assignment reports its LAST line, not
its first", and assumed PUC wants the first. That was backwards. Measured, three
chunks, both engines, same harness:

    chunk                       lua54ref        wua
    a = 1 <nl> + <nl> 2         3               1,3
    a = 1 <nl> + 2              2               1,2
    local b = {10} <nl> a = b[1] <nl> + <nl> b[1] <nl> b = 4
                                1,3,4,3,4,5     1,2,5

So PUC's line event for an assignment sits on the line of the LAST sub-expression
evaluated (the SETGLOBAL/SETTABLE instruction), not on the statement's first token.
Our model fires at the statement start, which is why every db.lua trace mismatch
after the loop/if work was an assignment spanning lines: ours is one event on line
1, PUC's is one event on line 3 (case A).

That also explains the "+1 event" cases: with X and Y newlines inserted, PUC
reports 3 and 4 alternately (the operands), we report the statement start once.

No code change this round: the rule is now known and unambiguous, and the next
attempt needs the hook to fire at the last-evaluated operand's line for
assignments (and the analogous rule for local declarations, which the same data
shows: `local b = {10}` alone reports 2 in both engines, so plain declarations
already agree).

## 161: the 266-chunk replay was not a valid oracle

Item 158 reported "266 chunks compared, 0 mismatches" and called the line model
proven. That number is not trustworthy, and the reason matters: the replay ran each
chunk as

    pcall(function() local fn = load(s); if fn then fn() end end)

so the chunk executed inside an ANONYMOUS WRAPPER under pcall, with a fresh hook
state. That suppresses exactly the events in question. Run the same chunk the way
db.lua does -- `debug.sethook(f,"l"); load(s)(); debug.sethook()` on one line, at
function level -- and the same content differs:

    chunk                          lua54ref        wua
    a = 1 <nl> + <nl> 2            3               1,3
    a = 1 <nl> + 2                 2               1,2
    (db.lua's multi-line case)     1,3,4,3,4,5     1,2,5

A passing replay that cannot fail is not evidence. The replay harness has to call
the chunk the way the harness under test does before its count means anything; the
per-chunk table above is the trustworthy measurement.

What is still true from item 158: db.lua's chunks are extracted correctly (266 of
them), and the loop/if/while line work (items 149-151) is confirmed by the same
three-case table (the if and while cases match exactly).

## 162: an oracle for PUC's per-instruction lines (no bytecode parser needed)

Item 161 said the missing piece was PUC's instruction line table. It can be had from
the reference interpreter itself, with a COUNT hook and debug.getinfo:

    local function f (ev, line)
      local i = debug.getinfo(2, "l")      -- count events carry no line
      seq[#seq+1] = tostring(i and i.currentline or -1)
    end
    debug.sethook(f, "", 1)                -- every instruction
    pcall(function() local fn = assert(load(s)) fn() end)
    debug.sethook()

Per chunk, the instruction lines (9 and 10 below are the harness's own lines):

    A  a = 1 <nl> + <nl> 2       ... 3 3 ...            two instructions, both line 3
    B  a = 1 <nl> + 2            ... 2 2 ...            both line 2
    C  local b = {10} <nl> a = b[1] <nl> + <nl> b[1] <nl> b = 4
                                 ... 1 1 1 3 4 3 4 5 5 ...

Two rules fall straight out: an assignment's instructions carry the operands' lines
(3 and 4 alternating in C -- NOT the statement's start line 2), and a declaration's
carry its own line. Our single event at the statement start cannot express that
shape, which is why every remaining db.lua mismatch is an assignment spanning
lines.

This is the missing oracle: it can be run over all 266 extracted chunks and any
candidate rule can be scored mechanically instead of guessed. That is the next step
for db.lua, and it is now a measurable loop rather than a hunt.

## 163: db.lua -- scoring says 266/266, the file still fails. Do not trust the scorer yet.

Built the mechanical scorer item 162 asked for: run every extracted chunk in BOTH
engines through the SAME harness and diff the recorded sequences.

    harness A  (hook installed, then load, then call -- db.lua's exact shape)
        266 chunks, 266 identical, 0 mismatches
    harness B  (load first, hook installed, then call)
        266 chunks, 266 identical, 0 mismatches

db.lua itself still stops at :25 with `want=3 got=2`. The only structural difference
left is that db.lua's hook CONSUMES each expectation and raises from inside the hook
(table.remove + assert), while the scorer's hook only appends. A recorder cannot
fail, so the scorer cannot see this class of bug at all -- same trap as item 161,
in a new coat.

Two fixes landed while chasing it, both principled and both green-set neutral:
the call site's line is restored on return, and the per-frame last-line reset does
not run while the hook itself is executing (its own frame was resetting the state
and re-reporting the next chunk line).

So the scorer must be rebuilt to drive db.lua's REAL hook, with the expected lists
extracted alongside the chunks (the same-line instrumentation prints both). Until
that exists, "266/266" here means only "the sequences agree when nothing can raise".

## 164: a scorer that can actually fail -- baseline 10 / 266

Built what items 161-163 asked for: the chunks AND their expected lists, replayed
through db.lua's real hook (consume the expectation, compare, raise), with the
sethook/load/call on ONE line as db.lua has it. The reference validates the rig:

    lua54ref : 266 cases, 266 PASS, 0 FAIL
    wua      : 266 cases,  10 PASS, 256 FAIL, first failure case 11 "want=3 got=2"

So the rig can fail, which the two earlier ones could not. The rig is
scratch/wua/scorer.lua against scratch/wua/dbcases.txt.

Diagnosis of the first failure, and why a one-line rule cannot fix it: for a
multi-line assignment PUC emits SEVERAL line events, one per operand line, in
evaluation order (case C: 3 4 3 4 for `a = b[1] <nl> + <nl> b[1]`), while our
interpreter fires exactly one event per statement. Tried and measured:

    fire at the statement start (current)   first failure want=3 got=2
    fire at the LAST operand's line         first failure want=3 got=4   (also 10/266)
    fire at the FIRST operand's line        cannot produce 3,4,3,4 either

Both single-event rules score the same 10/266, so the fix is not a better line for
one event -- it is emitting per-operand events. That is the next piece of work, and
it now has a counter to move (10 -> 266) instead of an opinion.

## 165: case 11's instruction lines, and what files.lua:220 actually is

The 266-case scorer reports its first db.lua failure at case 11. Got that chunk's
PER-INSTRUCTION lines from the oracle (item 162):

    chunk                                 instruction lines   line events
    1  local b = {10}                      1 1 1              1
    2  a = b[1] <sp>
    3  + <sp>
    4  b[1]
    5  b = 4                               5 5                5
                                           3 4 3 4            3 4 3 4

The assignment spans source lines 2-4 and PUC emits FOUR instructions on lines
3,4,3,4 -- neither the statement's first line (2) nor its last (4). That comes out
of its code generator: instructions carry the lexer's current line when they are
emitted, and the parser has already consumed the operator (line 3) and the second
operand (line 4) by then. Reproducing it means modelling the emission order of
PUC's expression compiler, not picking a better line for one event. No code change;
this is why both single-event rules scored the same 10/266.

files.lua:220 is NOT a collector problem, which the old note claimed. Instrumented
f_close over the whole run: 18 closes, 5 of them on handles whose FILE* is already
0. A replica of lines 208-220 with a forced collectgarbage() before the close
still returns true and io.type says "file" -- the handle survives collection. So the
failing close is on a handle whose fopen produced NOTHING (0), and the earlier
600-handle section is where to look next, not the mark phase.

## 166: sweep hygiene -- the suite runner now refuses a dirty corpus

The sweep after today's fixes reported 32 rows, one of them `dbr.lua`: an
instrumented copy of db.lua I had left in the corpus directory was picked up by
`for f in *.lua`. An earlier probe had already deleted the real `big.lua` the same
way (item 144). Two runs of measurement were silently wrong because of it.

suite.sh now counts the .lua files first and refuses to run unless there are exactly
33, naming the reason. Verified: with one stray file present it exits 1 with

    suite.sh: expected the 33 corpus files, found 34 ...

The corpus is back to its 33 files, the runner is committed as docs/suite.sh, and
the corrected sweep is 21 PASS / 31 runnable (all.lua and main.lua are drivers) --
the same set as before today's work, with heavy and verybig still passing.

## 167: files.lua:220 -- the handle is finalized while the script still holds it

Table identity, not pointers, settled what the pointer log could not. Logging the
handle TABLE in both f_gc and f_close over a whole run:

    FCLOSE line=161 tab=...eb48 f=0 closed=1
    FCLOSE line=200 tab=...8ab8 f=1fd897fae00 closed=0
    FCLOSE line=220 tab=...5bfc8 f=0 closed=1     <- the failing one
    GCTAB  ...5bfc8 (one and the same table)

So the table closed at 220 was finalized by the collector earlier in the same run --
the handle was collected while the script still had it in `f`. The next
instrumentation answers the obvious follow-up: at the moment f_gc ran on it,

    GCTAB ...5bfc8 root=0 in=none envtop=2

the collector's own scan of globals and every live scope table found NO reference to
it. So the table really was unreachable to the mark phase at that instant, while a
later `f:close()` still reaches it. That is a missed root, not a stale pointer: the
value survives somewhere the collector does not look (or was dropped from the scope
and the scope's table kept a copy the scan cannot see).

Not fixed. The next step is to log the handle's creation and every env write that
stores it, so the cycle that misses it can be named. files.lua is one assert away
from :220 and this is the only thing standing in front of it.

## 168: error-message wordings that now match lua54ref exactly

Five classes fixed in one pass, each verified against the reference on the same
chunks (errors.lua's checkmessage cases):

  local / upvalue / global. A name found in a scope owned by the RUNNING function
  is a local; found in an enclosing function's scope it is an upvalue; not found is
  a global. The call frame's scope now carries `fnid` and blocks inherit it.

      local a,b,cc; (function () a.x = 1 end)()
          before: (local 'f')     [a STALE name from an earlier error]
          after:  (upvalue 'a')   lua54ref: identical
      local t; t.x = 1
          after:  (local 't')     lua54ref: identical

  bad 'for' <part>. PUC words it "bad 'for' initial value (number expected, got
  table)" -- with "value" only for the initial, and with the VALUE's type name:

      for i = {}, 10 do end      -> bad 'for' initial value (number expected, got table)
      for i = io.stdin, 10 do    -> ... got FILE*      (io handles are named FILE*)
      for i = 1, {}, 10 do end   -> bad 'for' limit (number expected, got table)
      for i = 1, 10, print do    -> bad 'for' step (number expected, got function)

  two of a kind. "attempt to compare two function values" instead of "compare
  function with function".

  integer representation. "number has no integer representation" without the
  "(constant '1.5')" suffix our varinfo added.

  pcall's pending name. `pcall(nil)` reported "attempt to call a nil value (global
  'pcall')" -- pcall's own call site leaked into the protected call. It is cleared
  for the duration now: "attempt to call a nil value". (The reference also omits the
  position prefix for that one; ours still prints it. Separate, smaller.)

errors.lua still stops at :30 -- these were five of its ~22 message cases. Green set
10/10 on the files that exercise messages and hooks.

## 169: __name in type messages, and the varinfo rule for "no integer representation"

PUC names a value by its metatable's __name when it has one:

    local t = setmetatable({}, {__name = "My Type"})
    t + 1                 -> attempt to perform arithmetic on a My Type value
    math.sin(t)           -> ... (number expected, got My Type)
    math.sin(io.stdin)    -> ... (number expected, got FILE*)

wb_lv_type_name_of now reads a raw __name (no __index while formatting an error),
and the C-argument and arithmetic messages use it.

And a rule that cost a regression before it was right: "has no integer
representation" carries the operand for a VARIABLE or FIELD but not for a
CONSTANT.

    1 & 1.5            -> number has no integer representation            (bare)
    math.huge << 1     -> number (field 'huge') has no integer representation

Removing the varinfo outright (item 168) satisfied the first and broke math.lua's
`math.huge << 1`; suppressing it only for constants satisfies both. Both verified
against lua54ref, and math.lua is green again.

Green set 18/18. errors.lua still stops at :30 with the remaining message cases
(light userdata, "FILE* expected, got My Type", the C-function name in "bad argument
#1 to '?'" -- we do not carry a name for a C function passed as a value).

## 170: C functions now have names, so argument errors name them

"bad argument #1 to '?' (number expected, got FILE*)" was our worst message: our
C function value is a (fn, ud) pair with no name, so a function passed as a VALUE
-- pcall(math.sin, x) -- could not be named at all.

Registration now records name -> function in one table keyed by "fn:ud" (the ud
matters: m_trig1 serves sin, cos, tan, ... through its ud), each library's
registration block supplies its prefix, and `wb_lv_call_value` tracks the running
C function so an error inside it can look the name up. The function's own
registered name wins over the call site, which for pcall(f) has no name at all.

    pcall(math.sin, io.stdin)   -> bad argument #1 to 'math.sin' (number expected, got FILE*)
    pcall(math.floor, "x")      -> bad argument #1 to 'math.floor' (number expected, got string)
    pcall(string.rep, "x", "y") -> bad argument #2 to 'string.rep' (...)

Also: PUC's luaL_error adds luaL_where(L,1), which for a C function is the empty
string, so an argument error carries NO position prefix. Ours printed
"cn4.lua:1: bad argument ..."; now "bad argument ...".

Green 19/19 (constructs included). errors.lua still stops at :30; the remaining
cases I have measured are the light-userdata messages and "(FILE* expected, got My
Type)" (a typecheck that should fail and does not).

## 171: the base expression names itself, and an __name in every operation message

`aaa.bbb:ddd(9)` reported (upvalue 'aaa') -- the LAST subexpression evaluated -- while
PUC names the base that actually failed, "attempt to index a number value (field
'bbb')". set_pending_from_node() now points pending_name/what at a syntax node
before it is indexed (and before a method call evaluates its receiver), and
wb_lv_index prefers that over whatever the previous subexpression left behind.

Every operation message also takes the value's __name now, not just the C-argument
ones: arithmetic, bitwise and comparison all use type_name_of, and the binary path
in wb_lv_arith (not just unary minus) was still printing "table" for a __name'd
table. Measured identical to lua54ref:

    XX + 1        -> attempt to perform arithmetic on a My Type value (upvalue 'XX')
    1 + XX        -> same
    XX < XX       -> attempt to compare two My Type values
    ~XX           -> attempt to perform bitwise operation on a My Type value (upvalue 'XX')
    ~io.stdin     -> ... on a FILE* value (field 'stdin')
    t.x.y         -> attempt to index a nil value (field 'x')
    aaa.bbb.cc    -> attempt to index a number value (field 'bbb')
    nil.x         -> attempt to index a nil value (upvalue 'g')

Green 19/19. errors.lua still :30; left in its message list: the light-userdata
case (we do not create light userdata at all -- D.setuservalue is absent), "(FILE*
expected, got My Type)" (a typecheck that should raise and does not), and one
missing "has no integer representation" error.

## 172: integers are integral, and a C-argument error carries its CALLER's position

Two corrections with real semantics behind them:

wb_lv_tointeger accepted any float and truncated it, so string.rep('a', 3.3)
quietly returned "aaa". PUC's conversion is F2Ieq: only an INTEGRAL float
converts. Now 3.3 raises "bad argument #2 to 'string.rep' (number has no integer
representation)" while 3.0 still converts, and string.sub(s, 2.5) raises too.

An argument error's position is the CALLER's, not the callee's: luaL_where(L,1)
from inside a C function is the Lua frame that called it, and the empty string
when that caller is C. So

    pcall(math.sin, io.stdin)                     -> bad argument ... (no position)
    pcall(function() return math.sin(io.stdin) end) -> pf.lua:4: bad argument ...

Both verified against lua54ref. The string library also registers its C
function names now ('string.rep', 'table.concat') instead of the bare 'rep'.

Green 19/19. errors.lua still :30. Known imperfect: an anonymous-function caller
reports line 0 in one shape, and check_i says "has no integer representation" where
PUC says "(number expected, got table)" for a non-number argument.

## 173: "(%s expected, got %s)" for the table library, and a type is named, not counted

arg_type_err() now produces PUC's shape for a wrong-type table argument, with the
function's registered name and the value's __name:

    pcall(table.concat, 3)        -> bad argument #1 to 'table.concat' (table expected, got number)
    pcall(table.insert, "x", 1)   -> bad argument #1 to 'table.insert' (table expected, got string)

check_i distinguishes the two cases PUC separates: a NUMBER that is not integral has
"no integer representation", anything else is the wrong type:

    pcall(string.rep, 'a', {})    -> bad argument #2 to 'string.rep' (number expected, got table)
    pcall(string.rep, 'a', 3.3)   -> bad argument #2 to 'string.rep' (number has no integer representation)
    pcall(string.sub, 'abc', "x") -> bad argument #2 to 'string.sub' (number expected, got string)

All five verified identical to lua54ref. Green 19/19.

Still open in errors.lua's message list: comparison between values of DIFFERENT
types both spelled "table" (ours says "compare two table values" where PUC says
"compare table with My Type"), the light-userdata case (debug.setuservalue does not
exist here -- we have no light userdata), and two calls that return false instead of
raising ('(FILE* expected, got My Type)', io.write, collectgarbage).

## 174: comparison compares NAMES, not kinds

Two tables whose __name differs are not "two table values". PUC's luaG_ordererror
compares the type NAMES, which type_name_of supplies:

    {} < XX        -> attempt to compare table with My Type
    XX < io.stdin  -> attempt to compare My Type with FILE*
    XX < XX        -> attempt to compare two My Type values
    1 < "x"        -> attempt to compare number with string

All four identical to lua54ref. Green on the 19-file set.

## 175: three argument checks that were silently skipping

io.write, io.input and collectgarbage accepted any value and did nothing, where PUC
raises. That is a correctness gap, not a message gap -- the call SUCCEEDED.

    (io.write or print){}         -> bad argument #1 to 'io.write' (string expected, got table)
    (collectgarbage or print){}   -> bad argument #1 to 'collectgarbage' (string expected, got table)
    io.input(setmetatable({}, {__name="My Type"})) -> bad argument #1 to 'io.input' (FILE* expected, got My Type)
    io.input({})                  -> bad argument #1 to 'io.input' (FILE* expected, got table)

io.input accepts a string (a filename) or a real file handle only; a table with
is_userdata is a handle, any other table is not. Verified against lua54ref.

errors.lua now has exactly ONE message mismatch left, measured by instrumenting
checkmessage: the light-userdata case, which needs debug.upvalueid/setuservalue and
a light-userdata type we do not have at all. Green 19/19.

## 176: light userdata exists, and a stripped dump really is stripped

debug.upvalueid returned one of our internal tables, so type() said "table" where
PUC says "userdata", and debug.setuservalue did not exist at all. A light userdata
is now a table with is_lightud and an identity pointer, cached so the same cell
gives the same value:

    type(x)        -> userdata          (only MESSAGES say "light userdata")
    tostring(x)    -> userdata: 0x...
    setuservalue(x, {}) -> bad argument #1 to 'debug.setuservalue'
                           (userdata expected, got light userdata)
    getuservalue(x) -> nil
    upvalueid(f,1) == upvalueid(f,1) -> true

string.dump(f, true) marked nothing, so a reloaded "stripped" function kept its
source name, its line numbers and its variable names. The blob now carries the strip
mark; load clears src/defline/endline and sets fn->strip, after which an error reads
"?:-1:" with no varinfo -- measured identical to lua54ref on all four shapes:

    stripped:    ?:-1: attempt to perform arithmetic on a table value
    not stripped: st.lua:8: attempt to perform arithmetic on a table value (local 'a')

With both, errors.lua has ZERO message/checkerr mismatches (measured by
instrumenting both helpers). It now dies of "not enough memory" instead -- deep
recursion with no call-depth limit, which is the next real gap (cstack.lua wants the
same "stack overflow").

## 177: the string library checks its subject, and method arguments are numbered without self

Not one string function verified its subject: string.len({}) returned something,
and `aaa:sub()` (a table with __index = string) produced an EMPTY error where PUC
says "calling 'sub' on bad self (string expected, got table)". All sixteen entry
points go through check_str_arg now, which accepts a string or a number and words
the failure by how it was called:

    aaa:sub()            -> calling 'sub' on bad self (string expected, got table)
    string.len({})       -> bad argument #1 to 'string.len' (string expected, got table)

And PUC numbers a method call's arguments WITHOUT the implicit self, so the same
call reports a different index:

    ('a'):sub{}          -> bad argument #1 to 'sub' (number expected, got table)
    string.sub('a', {})  -> bad argument #2 to 'string.sub' (number expected, got table)

argnum() applies that rule in every argument-error helper. Verified against
lua54ref on eight shapes; the "(string expected, got table)" and index both match.

Green 19/19.

errors.lua's next wall, measured: several of its chunks are LONG programs (hundreds
of assignments) built to test errors raised while building an error message, and
ours dies with "not enough memory" on them instead of naming the global. That is the
next thing to measure -- whether the message path itself allocates without bound.

## 178: chunk ids cut at the first newline, and a 45-byte budget that must be respected

PUC's luaO_chunkid shows only the first line of a string source, at most 45 chars,
and appends "..." only when something was cut:

    load("while 1 do\n  local a\nend")  -> [string "while 1 do..."]
    load("return 1 +")                    -> [string "return 1 +"]      (nothing cut)
    load(<200 assignments>)               -> [string "aaa = x1; aaa = x2; ..."]

Ours kept the whole first 45 chars including newlines. Fixing that, the first
version set the copy limit to the NEWLINE's offset instead of the buffer's, so a
source whose first newline sat past byte 45 wrote past chunkbuf and literals.lua
died with an access violation (0xC0000005, "testing scanner"). The limit is now the
lesser of the newline offset and 45. Verified identical to lua54ref on all three
shapes; green 19/19 restored.

Still divergent, and visible on every error from the standalone host: our traceback
says "--- frames (0) ---" where PUC prints "[C]: in function 'assert'" and the Lua
frames. That is the next surface to build, together with errors.lua's "not enough
memory" (our arena never reclaims, so a few hundred megabytes of later tests
exhaust it).

## 179: tracebacks stop inventing a name for a call made from C (PARTIAL)

Measured against lua54ref on

    local function inner() error("boom") end
    local function outer() inner() end
    xpcall(outer, debug.traceback)

    ref:  [C]: in function 'error'
          tb:1: in upvalue 'inner'
          tb:2: in function <tb:2>
          [C]: in function 'xpcall'
          tb:3: in main chunk
          [C]: in ?

Ours carried the call site's pending name into the frame about to be pushed, so a
call made FROM C (xpcall's protected call) was labelled with whoever called xpcall:
we printed "in global 'xpcall'" as a LUA row about the callee. Frames pushed while
a C function is running now clear the name, and a call whose name is unknown prints
PUC's "in function <chunk:defline>" shape.

STILL DIVERGENT, measured: (a) the kind is missing where the name survives, so
"in upvalue 'inner'" prints as "in function 'inner'" -- pending_what is cleared
before the frame is pushed; (b) a C call replaces the chunk's frame at the same
index (the tail-call reuse rule fires for it), so "in main chunk" and the trailing
"[C]: in ?" never appear. Both need the frame stack to carry the call-site name and
kind per push, which is a small rework rather than a formatting change.

Green 19/19; db.lua and calls.lua unchanged.

## 180: the chunk is a FRAME -- "in main chunk" and the trailing "[C]: in ?" exist now

The top-level chunk was executed through wb_lv_exec_root with no call frame at all,
so a top-level debug.traceback printed the header and NOTHING:

    before:  here
             stack traceback:
    ref:     here
             stack traceback:
                     tb:1: in main chunk
                     [C]: in ?

wb_lv_run now pushes a frame for the chunk (a synthetic function named "=chunk"
whose lifetime is exactly the frame's), and a call records the CALLER's line in the
caller's row, so the chunk row shows the line it is calling from. Two measured
shapes are now byte-identical to lua54ref:

    print(debug.traceback("here"))
    local function f() error("x") end
    xpcall(f, debug.traceback)

       here                                   tb:2: x
       stack traceback:                       stack traceback:
           tb:1: in main chunk                    [C]: in function 'error'
           [C]: in ?                              tb:2: in function <tb:2>
                                                  [C]: in function 'xpcall'
                                                  tb:3: in main chunk
                                                  [C]: in ?

Still divergent, measured, all one class: a function reached by a TAIL call has no
call-site name, so its row prints the unnamed "in function <chunk:line>" shape where
PUC prints "in upvalue 'inner'" and, for an elided chain, "(...tail calls...)".
Green 19/19 throughout.

## 181: cur_cf is only current while a C BODY runs, so a Lua-to-Lua call is not "from C"

The traceback decides "this call has no call-site name" by asking whether a C
function is running. cur_cf was set when a C function was CALLED and restored only
when it RETURNED, so while xpcall's protected call ran the Lua function, cur_cf was
still xpcall: every Lua-to-Lua call inside looked like a call from C, which cleared
the name and printed the definition form. It also meant the caller's row showed the
wrong line.

A Lua function's body now clears cur_cf (a wrapper around the interpreter loop saves
and restores it) and the frame push asks the CALLER's frame kind instead of cur_cf.
The traceback's local/upvalue split comes from wb_lv_name_kind, while the MESSAGE
vocabulary keeps the older local/global test db.lua:91 asserts on.

Measured against lua54ref:

    local function inner() error("boom") end
    local function outer() inner() end
    xpcall(outer, debug.traceback)

    [C]: in function 'error'
    tb:1: in upvalue 'inner'          <- was "in function <tb:1>"
    tb:2: in function <tb:2>          <- ours prints tb:1 (one line off)
    [C]: in function 'xpcall'
    tb:3: in main chunk
    [C]: in ?

Everything except that single line number matches. An explicit tail chain
(`local function t2() return t1() end`) still prints "in local 't1'" where PUC
prints "in function <tb:4>" followed by "(...tail calls...)": our tail continuation
runs the callee in the same row without marking the elision.

db.lua back to its previous failure (db.lua:25 wrong trace!!), errors.lua unchanged,
green 19/19.

## 182: "(...tail calls...)" -- PUC prints a marker where it elided a frame

PUC keeps ONE row per tail call but strips its current line (currentline == -1), and
luaL_traceback prints "(...tail calls...)" for such a row. We reused the frame
silently, so the elision was invisible. A tail continuation now leaves the calling
row with line 0 and pushes the callee's own row; the printer emits the marker for a
line-0 row. A tail callee also has no call-site name in PUC (getinfo reports an empty
namewhat), so its row uses the definition form.

Measured against lua54ref over three shapes -- a bare debug.traceback, a
`return f()` tail chain, and a named callee inside xpcall -- 19 of 20 output lines
are identical, marker and all:

       [C]: in function 'error'
       tb:1: in upvalue 'inner'
       tb:2: in function <tb:2>
       [C]: in function 'xpcall'
       tb:3: in main chunk
       [C]: in ?

The one remaining difference is a LINE NUMBER on a caller's row (ours reports the
callee's line, ref reports the line the call was made from) when the callee was
reached through a tail call. Same shape, wrong number.

Green 19/19; db.lua (db.lua:25 wrong trace!!), errors.lua and calls.lua unchanged.

## 183: tracebacks byte-identical on three shapes -- the call site line is not the defline

`wb_lv_call_lua_results` rewrites L->curline to the CALLEE's definition line before
the frame is pushed, so a caller's row recorded the callee's defline instead of the
line the call was made from. L->call_line is captured before that reset (and by the
tail recorder, which sets curline itself) and the frame rows use it.

Result, measured line for line against lua54ref over a bare debug.traceback, a
`return f()` chain and a named callee inside xpcall: 20 of 20 output lines identical,
including "in upvalue 'inner'", "in function <tb:2>", "(...tail calls...)",
"in main chunk" and the trailing "[C]: in ?".

Green 19/19. db.lua still stops at db.lua:25 ("wrong trace!!"), which compares a
hook-generated trace rather than a traceback.

## 184: an empty function body has ONE active line, not two

debug.getinfo(f, "L").activelines added the DEFINITION line whenever the body was
empty, on top of the implicit RETURN's line:

    function (a, b)      ref: act = {11}      ours: act = {10, 11}
    end

    function (a, b, ...) end   ref: {8}   ours: {8}   (one line, so invisible)
    function () end            ref: {13}  ours: {13}

The define line is only the same line as the close for a one-line function, which is
why the bug hid. Removing it makes all three shapes identical to lua54ref, and the
empty-body case in db.lua (checkactivelines at db.lua:245) now passes.

db.lua still stops at the first trace comparison (db.lua:25): instrumenting the file
shows exactly THREE chunks whose line-event sequence differs from PUC's, out of the
~60 db.lua checks, and after skipping those it reaches db.lua:222, i.e. the active-
lines section -- which this fix addresses.

Green 19/19.

## 185: the line hook cannot fire on expression lines -- measured and reverted

db.lua's remaining trace failures are all one class: a statement whose EXPRESSION
spans several lines. PUC's line events follow the line table of its BYTECODE, so a
multi-line expression reports each line:

    source (X, Y are runs of newlines):
        local b = {10}
        a = b[1] X + Y b[1]
        b = 4
    ref:  1,3,4,3,4,5        ours: 1,2,5,6

Firing a line event at every expression node (letting the line-change rule collapse
repeats) is the obvious approximation and it is WRONG -- measured:

    (X=1,Y=1)  want 1,3,4,3,4,5  produced 1,2,3,2,5,4,5,6

It over-fires because AST nodes do not correspond one-for-one to bytecode
instructions. Reverted, with the measurement in the comment so it is not retried
blindly. Statement-granular events stay.

This is a genuine limit of an AST interpreter without a line table: emulating PUC's
hook exactly needs a per-instruction line table, not more hooks in the evaluator.

## 186: type() says "userdata" for a file handle, and io.write rejects nil

type(io.stdin) answered "FILE*" -- the MESSAGE vocabulary leaking into type(), which
should say "userdata" for both file handles and light userdata; only errors
distinguish them. io.write also skipped a nil argument silently where PUC raises:

    type(io.input())     ref userdata   was FILE*
    type(io.stdin)       ref userdata   was FILE*
    io.write(nil)        ref bad argument #1 to 'write' (string expected, got nil)
                         was: silently written (nothing)

Both verified against lua54ref. files.lua moved from :35 to :220, its previous
deepest point -- the GC missed-root case there is the next real bug in that file.

## 187: two file methods that did not exist, and "attempt to use a closed file"

The handle metatable had close/flush/read/seek/write. PUC has seven:

    ref: close,flush,lines,read,seek,setvbuf,write
    was: close,flush,read,seek,write

f:lines() is NOT io.lines(path): it reads the handle's own stream and must leave the
handle OPEN and usable afterwards (files.lua:35, :220 read the same handle again).
It shares the stream through the "__std" marker, which iter_lines_call already
treats as "never fclose, never clear the slot".

setvbuf(mode [, size]) takes "no"/"full"/"line"; an invalid option raises
`bad argument #2 to 'setvbuf' (invalid option 'x')`.

Closed handles now say what PUC says instead of returning nil:

    f:read("l") / f:write / f:seek / f:close / f:setvbuf on a closed handle
        -> attempt to use a closed file

including close() itself, which PUC also rejects. All verified against lua54ref.

files.lua now fails at :138 -- `local f <close> = assert(io.open(file, "w"))` gets a
handle that is ALREADY closed, in a file that opens ~600 handles first. The stricter
closed-file check exposed it rather than introduced it: something closes a live
handle, which is the same missed-root/lifecycle class as the old files.lua:220.

## 188: a file's __close is the FINALIZER, and io.type had two definitions of "closed"

PUC's handle metatable points __close at its gc function, not at f_close:
`local f <close> = io.open(...)` followed by an explicit f:close() must NOT raise at
scope exit, while a plain double f:close() still does. We pointed __close at f_close,
so every `<close>` block that closed its handle explicitly blew up at scope exit
(files.lua:138). Measured:

    explicit close ok:  closed file      after block ok
    second f:close():   attempt to use a closed file

io.type also had two notions of closed: it read a "closed" flag that some close
paths did not set, so it answered "file" for a handle every operation rejected. It
now reads the same cleared slot get_file reads. Its message was also interned with a
fixed length of 5, so a closed handle printed "close" -- measured, fixed, and now
identical to lua54ref: "file" / "closed file" / nil for a non-handle.

files.lua moved :138 -> :215, where a handle that io.type reports as OPEN is rejected
as closed by the very next f:write on the same line: the table is finalized while
still held, i.e. the GC root bug the old files.lua:220 diagnosis pointed at.

## 189: an open-stream registry, because FILE* addresses are recycled

Instrumenting the finalizer on files.lua printed 1804 finalizations, and several of
them closed the SAME address -- 00000268f9a3ae00 closed over and over. A FILE* is
freed and handed straight back to the next fopen, so a handle table collected late
finalizes a stream that now belongs to somebody else: a live file closed from under
the code using it.

Streams we open are now recorded in a set (__wua_filereg, keyed by address) and both
f:close and the finalizer close a stream ONLY if it is still in that set, then remove
it. A collected handle still closes its file (verified: 300 dropped handles followed
by collectgarbage leaves the process able to open a new one), but a recycled address
is never closed twice.

files.lua still stops at :215, so a LIVE handle table is still being finalized -- the
registry only makes the damage conditional, it does not fix the missed root. The
remaining work is the mark phase, not the finalizer.

## 190: files.lua:215 is the collector, proved -- and it is not a missed _G root

Two measurements, both instrumented:

1. Every finalization with a live stream was checked against the live roots (a scan of
   _G's entries and of every active scope's table). 1804 finalizations, ZERO of them
   in _G or in any scope: the objects being finalized really are unreferenced, so the
   old "the mark phase misses the global" theory is WRONG.

2. Holding one extra reference changes the failure:

       f = assert(io.open(file, "w"))   REF = {f}
       ... 250 lines later ...
       io.type(f)     -> file     io.type(REF[1]) -> file      (write succeeds)

   without REF, io.type(f) says "file" and the very next f:write on the same line
   reports "attempt to use a closed file". So the handle becomes unreachable while
   the code is still using it, i.e. the collector finalizes it -- but not because
   _G["f"] is unmarked, since that is exactly the reference that fails.

The remaining suspect is the finalizable-object separation: a table that carries a
__gc is queued by scanning L->mtab for entries whose gcgen is not the current epoch,
and marking is done in two propagate passes around it. Something there decides a
reachable handle is finalizable while a second, ordinary reference to the SAME table
keeps it alive -- worth instrumenting at the separation itself (which entry, which
epoch) rather than at the finalizer.

Registry work (item 189) is committed and green; no code change in this item.

## 191: exactly ONE of 1804 finalizations is reachable -- and it matches an ACTIVE SCOPE

Narrowing files.lua:215. An explicit collectgarbage() right before the failing write
proves the collector is the cause:

    P1  file        collectgarbage("collect")     P2  closed file

Scanning the live roots at the moment of each finalization (L->globals, every
L->envst[i]->t and ->envtbl, the value stack, the vararg array):

    1804 finalizations with a live stream ... 1 reachable, 1803 genuinely garbage
    that one: reachable_via=scope envtop=7 nframes=2

So the collector is finalizing a handle table that an ACTIVE SCOPE holds -- and the
scan matched on identity (envst[q]->t == handle_table), which is itself the clue: the
mark phase walks L->envst[i]->t as a root, so a table equal to a root cannot be
unmarked unless the root list it walked was not the one present at finalization time,
i.e. the scope was created after the mark phase began (a push during the collection)
or the entry is stale.

Tooling note: the instrumented edit that produced this number corrupted
wb_lv_eval.c (4850 changed lines, wb_lv_error's definition lost) and had to be
reverted from HEAD. Land instrumentation in small patches and check `git diff --stat`
before building; the build catches it, but only after the file is ruined.

## 192: where files.lua:215 stands, and the corpus today

The revival guard (skip a queued finalizer when the object was marked again this epoch)
was written, built and measured: files.lua is UNCHANGED at :215, so the reachable match
reported in item 191 is not that path. Reverted rather than kept as dead policy.

Reduced repros that DO pass on both engines, narrowing the trigger: 600 handles dropped
without closing then one live handle survives collectgarbage(); a handle assigned to a
table survives; 60 open/close cycles then the files.lua:208-215 sequence survive. The
trigger needs more of files.lua's history than any of these, and the instrumented scan
says the finalized table is referenced from an active scope -- which the mark phase
treats as a root, so the remaining possibility is that the finalizer runs while the
scope holding it has been popped (envst has moved on) and the value lives in a closure
scope the roots list does not include.

Corpus tally, measured this run against the 33-file guard corpus plus the probe files
left in the directory (38 total): 26 pass, 12 fail.
    fail: all big calls closure coroutine cstack db errors files gc goto main

## 193: cstack.lua reaches its coroutine-close chain; our unwinding is flat, not nested

cstack.lua now gets past every pattern/recursion case and stops at :108, the 1000-deep
`coroutine.close` chain. Measured against lua54ref on the same chain:

    ref:  count=197  (the cascade dies at PUC's C-call limit)
    ours: count=1000 (every coroutine closes)

Two attempts at emulating the limit, both measured and both reverted: a plain depth
counter around the fiber switch never incremented (in_close was already 0 when the
next close entered), and a cascade counter with save/restore had the same result --
which means our __close handlers do not run inside the close() C frame that started
the cascade; they are unwound somewhere else. Before adding another limit, find where
that is: the closing coroutine's <close> runs and its nested coroutine.close() sees a
clean in_close, so the C frame that closes the chain is not the one cfn_close set up.

Also re-verified after the revert: the tree builds and files.lua/gc.lua are where they
were (files.lua:215, gc.lua:463).

## 194: why the close cascade is flat -- each close is at depth 1, not nested

Item 193 said the cascade counter never incremented. The reason is that the chain is
not nested AT ALL in our engine: closing the last coroutine closes the previous one,
which is already dead or closes immediately, so the 1000 closes happen one after
another at the same depth. PUC's 197 comes from real nesting: A's __close closes B
while A is still suspended inside its own close, so the C stack grows to its limit.

That difference is the same one the comment on cfn_close admits: `closing only marks
the coroutine dead` because to-be-closed variables inside a closing coroutine are not
unwound through the C stack. Until close() actually unwinds a suspended coroutine (and
its <close> variables run inside that close), there is no depth to count and no
"C stack overflow" to report -- the limit is a symptom, not the feature.

Next step on this thread is therefore unwinding, not a counter.

## 195: the cascade IS measurable -- ref nests 99 deep, we nest 1

Single-coroutine unwinding is correct (a suspended coroutine with a <close> closes it
and reports dead, identical to lua54ref). The chain is different, and the difference
is nesting, measured from Lua by counting active __close handlers:

    local active = 0
    ...

    ref:  count 99   max_active 99      (each __close closes the previous one WHILE
                                         still inside its own handler)
    ours: count 400  max_active 1       (every handler completes before the next)

So the handlers never overlap in our engine: `coroutine.close(previous)` called from
inside a handler runs the previous coroutine's handler only after the current one has
returned. That is the whole of it -- no counter can see depth that does not exist.
Either the closing fiber's unwind is deferred until the switch returns, or previous is
already CO_DEAD by the time its own handler asks to close it.

## 196: FOUND IT -- the fibers share ONE env stack, so a close from inside a coroutine
##           unwinds the wrong environment

The isolation is clean and reproducible:

    closing a suspended coroutine FROM THE MAIN THREAD   -> its <close> runs
    closing the same coroutine FROM INSIDE ANOTHER ONE    -> returns true, handler
                                                            never runs, log empty

Instrumented trace of the failing path:

    CLOSE-IN  co=...ae10 state=suspended started=1
    YIELD-return co=...ae10 closing=1                       (the fiber did resume)
    ENVCLOSE  base=1 has_err=1 envtop=2                     (an unwind did run)
    CLOSE-OUT co=...ae10 err=0                              (clean, nothing closed)

The unwind ran with base=1 and envtop=2, i.e. it closed the env at index 1 -- but that
is the OUTER coroutine's scope: L->envst is a single shared stack and both coroutines
push into it, so the inner coroutine's scope was OVERWRITTEN by the outer's. The main-
thread case works because nothing else occupies index 1.

This is the same shape as the closure problem (item 122): per-coroutine state living in
per-VM state. The fix is a per-coroutine env stack (or an envbase offset each fiber
restores), not a counter and not a patch in close().

Tooling: instrumentation reverted, tree clean, build ok.

## 197: FIXED -- each coroutine gets its own scope stack (and main's is restored)

L->envst was one stack shared by the main thread and every coroutine, so two coroutines
pushing scopes overwrote each other's: a close() from inside a coroutine unwound the
OUTER one's environment and ran no <close> handlers (item 196's trace: base=1 envtop=2).

wb_lv_coro now owns `struct env **envst; int envcap`, saved and restored with the rest
of the interpreter state, and the main thread's array is saved/restored by the two
switch points that have no `prev` coroutine -- without that, returning to main left
L->envst pointing into a coroutine's array and literals.lua died of heap corruption
(0xC0000374), which is how the omission announced itself.

Measured after the fix:

    close(inner) from INSIDE another coroutine   ref: log "inner"   ours: log "inner"
    close(inner) from the main thread            ref: log "inner"   ours: log "inner"
    green 16/16 (literals, locals, events, strings, api, ... all pass)

And files.lua moved :215 -> :222: the handle that used to be finalized while the code
held it now survives to the read at :222, where the failure is an ordinary missing
feature (reading a number) instead of the collector eating a live object.

Still open: the close CASCADE nests 1 deep where PUC nests 99, so cstack.lua keeps its
:108; coroutine.lua:218 and gc.lua:463 unchanged.

## 198: f:read("n") rewritten as a numeral scanner -- 12 shapes now identical to ref

The old reader took any character in the numeral set into a buffer and leaned on
strtoll/strtod, which got four things wrong at once. Replaced with a scanner that
follows luaO_str2num's grammar and the stream discipline PUC actually has (nothing is
pushed back; only characters that can still belong to a numeral are consumed).

Measured identical to lua54ref for: -12.3 then "-", -0xffff then "+ ", .3 then "|",
5.E-3 then "X", 234e+13 then "E", 0xDEADBEEFDEADBEEFx then "x\n" (integer, wrapped),
0x1.13Ap+3e then "e", 0xABCp-3 = 343.5 and -0xABCp-3 = -343.5 (the exponent SIGN:
an earlier version parsed p-3 as p3 and returned 21984), a 1004-digit numeral (nil,
the zeros left in the stream for read("L")), and the five invalid sequences
".e+ 0.e; --; 0xX;" (consume ".", "0.e", "-", "0x", "X" respectively).

Traps found while getting there, all recorded in the code: 'e' is a hex DIGIT inside a
hex numeral and only an exponent in a decimal one (without that, 0Xdeadbeef... was cut
at its first 'e' and read back as 13); an exponent needs a digit before it (".e+" stops
after the '.'); hex numerals wrap into the integer range while decimal ones become
floats; and "0x" with no hex digit after it is not a numeral.

green 16/16 after the change. files.lua now reaches its line-generator section; the
reported failure is `files.lua:15`, which is the definition line of testerr, so the
real failing assert is misattributed and has to be found by bisection, not by the
message (our error line for an assert inside a nested function is the function's
definition line -- a separate defect worth its own item).

## 199: assert line attribution, exhausted iterators, io.lines() -- files.lua :22 -> :289

Three distinct defects, all measured against lua54ref:

1. LINE ATTRIBUTION (the one that hid the others). `wb_lv_call_lua_results`
   deliberately did not restore the caller's curline on return. So a C function called
   right after a Lua call -- `assert(testerr(...))` -- reported the line where testerr
   is DEFINED. Measured before/after:

       before:  attr.lua:2: assertion failed!      (testerr's `local function` line)
       after:   attr.lua:7: assertion failed!      (the assert line, == lua54ref)

   files.lua's failures had all been reported as `files.lua:15` for this reason; the
   fix made :222, :236, :254, :279 readable one after another. No green-file
   regressions (18/18, events/tracegc/gengc included).

2. EXHAUSTED io.lines ITERATOR. Calling it after it closed its file returned nil;
   PUC raises "file is already closed" (files.lua:254-255). The iterator table now
   carries a `closed` mark set at EOF. Also `f:lines()` on a closed handle now raises
   "attempt to use a closed file" instead of handing back a dead iterator.

3. io.lines() WITH NO NAME read stdin; it must read the CURRENT DEFAULT INPUT
   (files.lua:277: io.input(file) then count 6 lines). Measured: 3/3 on a 3-line file,
   identical to ref.

files.lua now stops at :289: `io.lines(file, table.unpack(t))` with 250 formats must
return 250 values from ONE iteration, i.e. the iterator has to honour read formats
rather than always reading lines. That is the next step, and it is a feature, not a
bug hunt: the format list has to be stored on the iterator and driven through the same
reader `f:read` uses.

## 200: files.lua :289 -> :443. The i/o library was half a stub and nothing said so.

Nine defects, each measured against lua54ref. What made them invisible for so long is
that files.lua never got past :289, so nothing below it had ever executed.

1. io.lines(file, fmt, ...) returned a lines-only iterator; the formats now drive it
   (250 formats -> 250 values, and >250 is refused with PUC's MAXARGLINE message).
2. That refusal was first placed AFTER the fopen, which leaked the handle and made
   files.lua:293's os.remove fail on Windows. Moved to the top: nothing is opened.
3. io.write/f_write on a handle that cannot be written returned the handle; now
   (nil, msg, errno) -- files.lua:297 and :377 check all three values.
4. f:read on a write-only handle returned nothing; now (nil, msg, errno) via the
   stream's error, while EOF still returns plain nil (:372).
5. An iterator over an unreadable stream raised nothing; it now raises strerror (:382).
6. io.read was a STUB: it read one line from stdin and ignored both the default input
   and every format. Rewritten to read the current default input with read_one, all
   formats, nil on first failure (:301-:326 passed immediately afterwards).
7. io.read("x") must raise "invalid format" -- the reader silently treated any unknown
   format as "l" (:301).
8. load(reader, name, mode, env) ignored env: the reader path has its own compile and
   never applied the fourth argument, so a chunk built from io.lines wrote to _G
   instead of the given table (:421 -- measured: _G.a set, t.a nil; ref is the reverse).
9. Inside io.lines(), the open handle must appear as a to-be-closed loop value
   (PUC returns iterator, nil, nil, handle and the for loop closes the 4th).

Item 9 is where it stops (:441-:446): the test reaches the loop's state variables with
debug.getlocal and expects "(for state)" names and a closable file among them. Wua's
debug.getlocal is a stub that returns nil and its generic-for has no named state
variables, so this is the next feature -- not an i/o bug.

green 18/18 after all of it.

## 201: io.lines returns FOUR values (iterator, nil, nil, handle)

PUC's io.lines is a generic-for statement: iterator, state, control, and the open handle
as the to-be-closed value, so leaving the loop closes the file. Wua returned one. Now it
returns four, with the handle built through the same path as io.open.

Two things that only showed up because of it, both measured:

  - io.lines on an unopenable file must RAISE (files.lua:247), while io.open returns
    nil, msg, errno. Returning the triple made :247 fail -- the regression appeared
    immediately and was fixed by raising with the open message.
  - a default-input iterator (io.lines() with no name) must NOT be closed: it is not a
    __std stream at all after the rewrite, so the loop's close value closed the default
    input and files.lua:409 died with "attempt to use a closed file". Default-input
    iterators are marked __std again and return NIL as the fourth value.

files.lua is back at :441-:446, which needs more than io: the test walks the loop's state
variables with debug.getlocal and expects "(for state)" names, then asserts the handle is
"closed file" after the loop. debug.getlocal is a stub returning nil and our generic-for
has no named state slots, so this is the same structural gap as the closure work (item
122): variables have no identity a debug API can name. It belongs there, not in i/o.

green 18/18.

## 202: collectgarbage("count") cannot match PUC without reclamation -- measured, reverted

gc.lua:463 asserts count rises by more than 8192 KB after two 4 MB strings exist.
Instrumented answer, with at_collect and live printed on every call:

    GC used=11683296 at_collect=11683232 live=83200
    GC used=15883280 at_collect=15883248 live=87200     (after a 4 MB string.rep)
    GC used=20077920 at_collect=20077888 live=87200

The arena DOES grow by 4 MB per string -- but the interpreter's automatic GC runs a full
cycle on each large allocation, so gc_used_at_collect is refreshed to within 32 bytes of
arena_used before every count call, and the delta is always ~0. What is left is the live
TABLE estimate (83-87 KB), which is why count shows 85 while 8 MB of strings exist.

Three formulas were tried, each measured, each reverted:
  - arena_used/1024        : gc.lua:463 passes, but :194 (gcinfo() < x after a completed
                             cycle) fails -- a monotonic counter can never fall.
  - live + str_bytes       : :194 fails for the same reason in the other direction: the
                             strings never die, so the number never comes down.
  - live + (arena_used - used_at_collect) : :194 passes, :463 fails again because the
                             auto-collect keeps the delta at zero.

The conclusion is structural, not a formula to tune: PUC's count is allocated bytes minus
what a cycle reclaimed. Wua's arena never reclaims anything, so it has no floor to fall
back to. Matching :463-:466 requires an arena that frees, which is the same work item as
file streams that stay open and scopes that stay allocated -- reclamation, not accounting.

Tree reverted to the last good state (gc.lua stops at :463, as before), with this record.

## 203: big.lua was never failing -- lua.c runs the main chunk in a coroutine

big.lua ends with a top-level `coroutine.yield'b'` (line 56). Our runner executes the
chunk as the main thread, so it failed with "attempt to yield from outside a coroutine";
ref's lua.c runs the chunk inside a coroutine, so a yield there simply returns to the
host. Measured under a wrapper that loads the file and resumes it in a coroutine:

    ref: rc 0 "OK"      ours: rc 0 "OK"

big.lua passes on both. The failure was the harness, not the engine.

Running the WHOLE corpus that way (chunk inside a coroutine, as ref does) gives 25 of 40
files passing on both engines. Several files fail on REF in that configuration too
(files.lua, errors.lua, all.lua, main.lua, coroutine.lua) because they expect to be the
main chunk or need `arg`/os.execute, so this wrapper is a useful cross-check, not a
replacement for per-file runs.

One real signal from it: locals.lua CRASHES (0xC00000FF) when the whole file runs inside
a coroutine, at its "to-be-closed variables in coroutines" section. It does not crash when
run normally, and the section passes in isolation, and 8 MB fiber stacks (up from 512 KB)
changed nothing -- so it is state accumulated earlier in the file, not stack depth.
Unresolved and worth chasing, because a crash is worse than a wrong answer.

Also measured in passing: nested coroutines (a coroutine resuming another that yields),
coroutine.wrap inside a coroutine, and yielding from a <close> handler all match ref.

## 204: FIXED -- the catch records were shared between fibers (the 0xC00000FF crash)

gdb gave the answer in one shot:

    #4 wb_lv_error_value (L=..., v=<Cannot access memory at address 0x0>) at wb_lv_eval.c:116
    #5 cfn_wrap_call (coro.c:493)
    #7 cfn_pcall (host.c:548)
    ... RtlUnwindEx / intrinsic_setjmpex ...
    unknown target exception 0xc00000ff

L->jmp was ONE heap array of jmp_bufs, realloc'd as catches were pushed, and only its
COUNT was saved per coroutine. A coroutine that pushed a catch therefore wrote its
setjmp record into the same array the resumer had its own records in -- and the index
was reused, so raising inside the coroutine longjmp'd into a frame that was no longer on
that stack. The crash was in the unwinder, which is why it was corruption-shaped and
nondeterministic (0xC00000FF one run, 0xC0000EE8 the next).

Same fix as envst (item 197): each coroutine owns `jmp_buf *jmp; int jmpcap`, saved and
restored with the rest of the interpreter state, allocated at creation, and the main
thread's array is saved/restored with main's scope stack. push_catch grows L->jmp using
jmpcap instead of realloc'ing per push.

Measured: locals.lua inside a coroutine (the wrapper that reproduced it) goes
0xC00000FF -> rc 0 "OK", and it still passes when run directly. green 18/18.

This also explains why the same file never crashed as a normal run: no fiber, no shared
array, no stale record.

## 205: map of what is left -- six files, two structural gaps, two features

Measured stop for every failing file after item 204, and what each one actually needs:

    errors.lua:30    arena exhaustion. Instrumented: the 1000-statement chunk
                     ("aaa = x1; ... aaa = x1000; aaa = bbb + 1") is loaded and run and
                     the failure is "not enough memory", not a wrong message -- the
                     message suite itself has 0 mismatches. Same root as gc.lua:463.
    gc.lua:463       collectgarbage("count") needs allocated-minus-reclaimed (item 202).
    files.lua:443    io.lines' close value must be reachable through debug.getlocal.
    db.lua:25        per-instruction line events (item 185).
    calls.lua:405    real upvalue cells (item 122).
    closure.lua:266  real upvalue cells.
    coroutine.lua:218 real upvalue cells (a <close> handler writes an upvalue and the
                     write is lost).
    goto.lua:203     real upvalue cells.
    cstack.lua:108   nesting depth in the close cascade (item 194-195): our unwinding is
                     flat, PUC's runs through the C stack.

Three of those six files are one item (upvalue cells) and two more are another (arena
reclamation). Neither is a patch: upvalues are resolved by name through the scope chain,
so cells mean changing how a variable is addressed; and the arena never returns memory, so
"reclaimed" has no meaning until something frees.

What is NOT a gap, measured today: big.lua (passes), heavy.lua and verybig.lua (pass),
nested coroutines, coroutine.wrap inside a coroutine, yielding from a <close>, close from
inside a coroutine, and the 18 green files.

## 206: table count underflow (the "not enough memory" that was not OOM) + three
##          message fixes

The "not enough memory" in errors.lua was NOT exhaustion. Instrumented in tgrow:

    TGROW REFUSE cap=134217728 count=18446744073709551615 nc=268435456

count is SIZE_MAX. `t[k] = nil` twice decremented it twice, because tfind() matches an
already-dead tombstone on purpose (that is what makes next(t, k) work after a delete), so
the second delete took the `count--` branch again. From then on `count * 2 >= cap` was
always true, every insert "failed", and the table whose cap was 134M reported out of
memory. Fixed by only decrementing when the slot was live, plus a `count > 0` floor.

Three message fixes, each measured against lua54ref:

    collectgarbage("nooption")  ref: bad argument #1 to 'collectgarbage'
                                     (invalid option 'nooption')
                                ours: returned 0 silently     -- errors.lua:30 caught it
    collectgarbage(1)           ref: ... (invalid option '1')
                                ours: (string expected, got number)
    getmetatable(io.stdin).__gc()      ref: bad argument #1 to '?' (FILE* expected,
                                             got no value)
    getmetatable(io.stdin).__tostring() (same)

The __gc/__tostring metamethods now type-check like every other file method, and an
ABSENT argument reports "got no value" while a wrong-typed one reports its type --
PUC distinguishes the two.

With those, errors.lua runs far past :30 and now stops on the ARENA (558 MB, a 32-byte
request failing) followed by an access violation. That is a separate problem with two
parts worth its own item: the arena has no ceiling so a long message suite walks it into
the wall, and after a failed allocation something writes through the NULL instead of
unwinding cleanly.

## 207: a top-level catch (no more NULL write after a failed allocation), and the
##          arena's real bill measured

wb_lv_error only longjmps when a catch exists (njmp > 0); with none it simply RETURNS,
so anything raised where nothing could catch it -- arena exhaustion during a parse, a
failed allocation inside the collector -- resumed in code that then wrote through the
NULL. errors.lua died with 0xC0000005 that way. wb_lv_run now installs a catch for the
whole chunk, so every raise unwinds to the host and is reported.

The arena's bill, measured at the point of failure by walking the slab chain:

    OOM req=64 slabs=8860 cap=566MB big=1 maxcap=11264KB

errors.lua holds 564 MB in 8860 slabs of 64 KB while lua54ref needs about 1 MB for the
same file. The largest single slab is 11 MB (one table's slot array). The rest is ~8.8M
small allocations, which for a file that makes on the order of 10^6 calls means we
allocate per call and never reuse -- scope environments are tables. That is the
reclamation item with a number on it now: not "the arena grows", but "8860 slabs and
566 MB for a test suite that needs 1 MB".

Not a fix in this commit, but two facts worth keeping: the crash is gone (the OOM now
returns an error instead of corrupting), and constructs.lua takes 119.6s where the same
file under lua54ref is immediate -- a performance profile worth taking before more
parity work, since a suite that slow hides regression signals.

## 208: the engine is ~90x slower than the reference on loops -- measured

Same machine, same file, warmed by the OS, 2M-iteration loop then 500k calls:

    local s=0 for i=1,2000000 do s=s+1 end     ref 0.02s   Wua 1.82s
    local function f(a) return a+1 end
      for i=1,500000 do s=f(s) end             ref 0.02s   Wua 2.26s

That is roughly 90-110x, and it is the reason constructs.lua takes 119.6s where ref
returns immediately. It is not a micro-inefficiency to tune: Wua executes an AST and
resolves a variable by NAME through the scope chain on every access, while PUC executes
register bytecode with upvalues in slots. The two structural items already on the list
(real upvalue cells, arena reclamation) are what a fix would be built on -- a variable
that has a cell has an address, and an address can be cached in the AST node.

Recording it because it changes how the suite should be read: a 120-second constructs.lua
means a regression there costs two minutes to notice, and any timing-sensitive test can
turn into a timeout rather than a failure. Parity work should treat speed as a
first-class blocker for the remaining files, not as polish.

## 209: cells cannot be keyed by NAME -- one scope may declare the same local twice

Step 1 of docs/plan-variable-cells.md was written and measured: cells created in parallel
with the name-keyed table on every env_set, with a cross-check on every read. The check
earned its keep immediately, on math.lua:

    CELLDBG 'x' cell(k=3) table(k=3)      -- same kind, different value

`local x = 1; local x = 2` is legal in ONE block. The scope's table has one 'x' (the
second declaration won), while a name-keyed cell array has one cell too -- and it holds
the first declaration's value. Both representations are "right" for their own question
and neither can be reconciled by name.

That kills the obvious design (one cell per name per scope) before it costs anything:
cells must be keyed by DECLARATION, and `env` already carries exactly that --
`decls` maps name to a declaration id for the upvalue work. The parser already assigns
those ids; step 2 should emit `(depth, decl-id)` and index cells by decl-id, not name.

Step 1's plumbing was reverted rather than left in: it allocated a cell per name and
could not be validated, so it would have been a wrong foundation for step 3. The plan and
this constraint stay.

## 210: parse-time declaration ids, and the collector's __gc is not a Lua call

Step 2a of docs/plan-variable-cells.md lands: every NAME node now records the declaration
it resolves to at parse time (`e->i`, -1 for a global), resolved against the scoped-local
stack newest-first. Nothing reads it yet -- it is the identity cells will be keyed by --
and WUA_DECLDUMP prints them. Measured on

    local x = 1
    local x = 2
    print(x)                        ->  print:-1  x:1        (the SECOND declaration)
    do local y = 10 print(x, y) end ->  print:-1  x:1  y:2
    local function f(a) local b = a + 1 return b + x end
                                    ->  a:3  b:4  x:1        (outer local, captured)

which is exactly the numbering a cell index needs: the two `x` declarations keep ids 0
and 1, so shadowing does not collapse them (item 209's finding).

Second fix in the same batch: the collector's `__gc` call was being type-checked as if a
script had called the metamethod, so every collected io.lines iterator raised "FILE*
expected, got table" -- files.lua dropped from :443 to :110. There is now an
`L->in_finalizer` flag set around the finalizer loop, and the check only applies to real
Lua calls. files.lua is back at :443.

errors.lua now exceeds 240 s: the arena pressure from item 207 is the cause, not a new
defect, and it is recorded there.

## 211: step 2b needs cells born at FIVE sites, not one -- measured list

Cells keyed by declaration id were added (env stores (id, cell) pairs; a cell is created
when a local declaration executes; reads cross-check). The check reported a missing cell
for every kind of binding the parser creates outside N_LOCAL:

    locals.lua   'setmetatable' decl=1  cell(none) table(function)   -- `local f = ...`? no:
                                                                     a local function name
    strings.lua  'f' decl=3             cell(none) table(function)
    attrib.lua   'files' decl=22        cell(none) table(table)
    events.lua   'x' decl=1             cell(none) table(table)

so the list a complete step 2b must cover, all measured:

  1. N_LOCAL with initialisers (done in the experiment)
  2. N_LOCAL without initialisers (done)
  3. N_LOCALFUNC names            -- the function name is a local too
  4. function PARAMETERS          -- bound at call time, no N_LOCAL at all
  5. generic-for / numeric-for control variables -- bound per iteration

Two other findings from the same experiment, both worth keeping:

  - `sc_decl` must filter by FUNCTION (P->scfn[i] == P->fnid), or a name inside one
    function resolves to another function's local with the same name.
  - pool nodes are RECYCLED: any N_NAME that does not set `decl` explicitly (the
    synthesized base of a method/field chain, for instance) carries the previous
    occupant's id. Every N_NAME site must set it, or the field must be cleared at
    spawn time.

Experiment reverted (the tree is back at step 2a, green 18/18): creating cells at only
one of five sites yields a representation that is wrong for the other four, and item 209
already showed what a wrong foundation costs.

## 212: the parser never declares parameters, local functions or for variables

`push_local` has one call site: plain `local`. Function parameters, `local function f`
names and for-control variables are created at RUNTIME by env_set, by name, and never
enter the parser's scoped-local stack -- so they have no declaration id, which is why the
step-2b prototype found cells missing for `f`, `msg`, `p`, `files` and `x` (item 211).
`local function f() f() end` works only because the call-time env holds the name; to the
parser, `f` is a global.

Consequence for the plan: step 2b is not five call sites, it is the parser learning to
declare every binding it currently delegates to the runtime, in the same order the runtime
creates them. The plan has been corrected with the revised order (2b parser-declares,
2c cells + cross-check gate at zero disagreements, 2d switch reads).

## 213: step 2b, first half -- parameters and local-function names are declared

Two of the three bindings the parser used to leave to the runtime now have declaration ids:

  * every PARAMETER gets an id (stored on the function node as `pdecl`), including the
    implicit `self` of a method;
  * `local function f` declares `f` BEFORE its body is parsed -- which is also what makes
    it recursive in Lua's own scoping -- and keeps the id on the statement.

Measured, `local function f(a, b) return a + b end`:

    DECL 'a' -> 1     DECL 'b' -> 2     DECL 'f' -> 0

The last one is the interesting number: `f` used to resolve to -1, i.e. the parser
thought `f` was a GLOBAL and only the call-time env made it work. That is the gap item
212 described, now closed for parameters and local functions. For-control variables
(`for i = 1, 3`, `for k, v in ...`) are the remaining site.

green 18/18.

## 214: hivememory embedded -- src/wb_lv_hive.h, verified on its own contract

WuBuOS and wubuwizard solve the allocation-and-identity class of problem with a hive
(stable slots + skipfield + freelist + per-tag budgets). Wua's open defects are that same
class, so the pattern is now embedded rather than reinvented per defect:
`src/wb_lv_hive.h` (docs/wua-hivememory.md maps each defect to a primitive).

The one property everything else rests on -- "a live slot's address never moves" -- is
tested directly in `tests/wb_lv_hive_test.c`, and the test found two real bugs in my first
implementation before any interpreter code touched it:

  * `skip[]` marks DROPPED slots, so a "first non-dropped slot" scan cannot tell a
    never-used slot from a live one -- it handed out live memory. Measured: 75 of 100
    slots corrupted, 50 of 50 survivors wrong. Fixed with a per-block high-water mark
    (`nused`): fresh slots come from `nused++`, dropped slots only from the freelist.
  * the validator treated slots beyond the high-water mark as live (`skip` is 0 there),
    reporting a healthy hive as broken.

Final run:

    stable: ok (moved 0)
    reuse: 150 emits, 50 reuses, blocks 25 -> 25 ok
    survivors: ok (bad 0)
    foreach: visited 100 live 100 ok
    locate: dropped ok live ok
    validate: ok

Not wired into the evaluator yet: env scopes are step 1 of docs/wua-hivememory.md, and
that step is gated on the 18-file green set like every other change.

## 215: interned-string bytes in the live set -- gc6.lua passes; gc.lua moves :463 -> :465

`collectgarbage("count")` was reporting a live-set estimate that ignored every interned
string, so 8 MB of strings showed as 2 KB (item 417). `wb_lv_intern` now accounts
`str_bytes` on both paths (short strings plus the `istr` header, long strings as
len + 1) and `count` includes it.

Measured, `string.rep` of 1 MB then 4 MB:

    ref   a 20.57   b 1044.88 (+1024.3)   c 5140.95 (+4096.1)
    ours  a 92.0    b 1117.0  (+1025.0)   c 5213.0  (+4096.1)

The deltas now match to the kilobyte (the absolute baseline is Wua's larger heap and is a
separate, benign difference). **gc6.lua passes** and is green; gc.lua got past :463, the
assertion that wanted the 8 MB to be visible.

Also in this batch: `collectgarbage("setpause")` and `("setstepmul")` are accepted and
return the PREVIOUS setting, which is what PUC returns and what gc.lua:31's save/restore
idiom needs; they were rejected as invalid options.

gc.lua now stops at :465:

    collectgarbage()
    assert(collectgarbage("count") >= m + 2^12 and
           collectgarbage("count") < m + 2^13)   -- one key was collected

A 2^22-byte string used as a weak-table KEY must be reclaimed when the entry dies, i.e.
`count` must FALL by 4 MB. Wua interns every string and never reclaims one, so this cannot
hold yet: long strings have to become mark-sweep objects (allocated from a hive arena and
dropped in the sweep) before :465 is reachable. That is the next piece of work, and it is
the same primitive the hive exists for.

## 216: long strings are heap objects -- registered, marked, swept; gc.lua:465 not yet

Long strings (> 40 bytes) now carry a header, are registered at intern time, are recorded
by the mark phase, and are swept: an unmarked one has its bytes removed from `str_bytes`.
Two failures on the way, both instructive:

  * marking by writing through the pointer (`hdr->mark = 1`) crashed every test with
    `0xC0000005` inside `gcmark` -- not every long string value comes from the interning
    path (a chunk name, a host buffer), so a header there is not ours to write. The mark
    phase now records pointers in a mark SET and the sweep compares against it.
  * `gctx` fields were assigned one by one and the new ones were left uninitialised, so
    the first `gcmark` read a garbage `g->strs` -- the same crash, different cause. Both
    are now explicit.

Measured on the shape gc.lua:456-470 uses (two 2^22-byte weak keys, one collect):

    ref   m 20.6    mid 8213.3    end 4117.2      (want 4116.6 .. 8212.6)
    ours  m 92.0    mid 4192.0    end 4192.0      (want 4188.0 .. 8284.0)

`mid` is 4 MB short and `end` does not fall at all, because the mark phase marks weak KEYS
in its first pass -- the string is recorded as reachable, so the sweep keeps it, and it
shows as live even though the weak entry holding it is cleared later in the same cycle
(`g9.lua` confirms the clearing itself works: `next(a) == nil` on both engines).

So the remaining step is ordering, not new machinery: a long string held only by a weak
key must not enter the mark set, or the long-string sweep must run AFTER weak clearing.
gc.lua:465 is the gate. green 19/19 (gc6.lua included).

## 217: long-string liveness matches ref; gc.lua:465 differs by PACING, not by liveness

Adding a birth epoch (`gc_birth_epoch`, bumped when a collection completes) so a string
born since the last completed cycle survives the current one fixed the "count after the
assignment" read:

    isolated block (m sampled fresh)
      ref   m 20.6  c1 8213.3  c2 4117.2    need c2 in [4116.6, 8212.6)
      ours  m 92.0  c1 8288.0  c2 4192.0    need c2 in [4188.0, 8284.0)   PASSES

    inside gc.lua (m carries the whole file's history)
      ref   m 61.4  c1 8254.0  c2 4158.0   entries 1
      ours  m 6215.0 c1 14411.0 c2 14411.0 entries 1

Both engines clear the dead weak entry (`entries 1 [str#4194304]`), so liveness is right.
The difference is WHEN each engine collects: ours runs a full mark/sweep at every
statement boundary once 512 KB of arena growth accumulates, so the 8 MB burst is
collected in the middle of the block; ref's incremental collector simply had not run yet
at the `c1` sample. Once the burst is protected by the birth epoch (which is why `c1`
now reads 14411 = m + 8196, matching ref's shape), the same collect then cannot drop it,
because that was the first completed cycle since the strings were born.

So :465 is a GC-pacing divergence, measured, not a liveness bug: ref frees the dead key in
the first collect after the burst, Wua needs one more cycle because it collects earlier.
Closing it means giving the collector PUC's incremental pacing (or a threshold tied to the
live set rather than to 512 KB of growth), which is a scheduling change with its own
regression surface (gc.lua's "pace" loop). Recorded as divergent, not as parity.

green 19/19 (gc6.lua included); gc.lua stops at :465.

## 218: the long-string mark set must be a hash; pacing change measured and rejected

Two measurements this stretch, both worth keeping:

  * The mark set started as a linear pointer list, so every collection was
    O(registry x marked) and constructs.lua went to **244 s**. It is now an open-addressed
    pointer set (load factor 1/2, rehash into the arena): **121.7 s**, and the baseline
    binary from before long strings existed (`wua_w230`) takes **122.4 s** on the same
    file -- so the long-string work costs nothing measurable now.
  * Pacing the collector off the reported estimate (PUC's "collect when it doubles") was
    implemented, measured at **constructs.lua 228.6 s**, and REVERTED. A program holding
    tens of thousands of live tables then allocates `live` bytes between collections,
    which is quadratic in the live count -- the exact behaviour the growth-based pacing
    was chosen to avoid. gc.lua:465 remains a recorded scheduling divergence (item 217)
    rather than something paid for with a 200x slowdown.

green 19/19 at 121.7 s for constructs.lua.

## 219: step 2b complete -- for-control variables are declared, with ids

The last binding site the parser used to leave to the runtime. Both loop forms now declare
their control variables for the BODY only (declared after the expression list, dropped
after the body, which is Lua's scope rule) and keep the ids on the statement node
(`pdecl`, shared with N_FUNC's parameter ids).

Measured, `for i = 1, 3`, `for k, v in pairs(t)`, then `for i = 1, 1` after `local x = 5`:

    'i' -> 1        (numeric for)
    'k' -> 2  'v' -> 3   (generic for)
    'i' -> 5  'x' -> 4   (a SECOND, distinct loop; x declared before it)

Every id is distinct, which is what a cell keyed by declaration needs: two `for i` loops in
one chunk are two declarations, not one name.

green 19/19. Step 2b (parser declares every binding) is done; 2c (cells at those sites,
cross-checked to zero disagreements) is next.

## 220: measured profile against PUC 5.4.8 -- the gap is structural (287x-453x)

`tests/bench.lua` (self-timed, run on both engines; PUC confirmed non-JIT):

    loop 2M      0.006 -> 1.724    287x
    call 1M      0.013 -> 4.827    371x
    upvalue 1M   0.011 -> 4.986    453x
    table 200k   0.004 -> 0.579    145x
    method 300k  0.004 -> 1.741    435x
    closure 100k 0.012 -> 1.588    132x
    string 20k   0.034 -> 0.151      4.4x
    sort 20k     0.004 -> 0.050     12.5x

Everything costing a name lookup or a call is 130-450x; everything whose work happens in
a C helper is single-digit. The library is not the bottleneck and the evaluator cannot be
tuned into parity. `docs/perf-research.md` records the plan this implies -- cells, then an
AST-to-register-bytecode compiler with a frame-based VM, then computed goto (15-20%,
CPython/Bendersky), then inline caches and quickening (1.25x-5.5x band, PEP 659 and
arXiv:2109.02958), with the AST evaluator kept as the conformance oracle.

## 221: register bytecode VM lands -- 10M-iteration loop 12.41 s -> 0.28 s (45x)

`src/wb_lv_bc.c` compiles the AST to register bytecode and runs it with computed-goto
dispatch: locals are FRAME REGISTERS (one load, no hash probe), arguments are registers
(no environment per call), and each instruction is one packed 32-bit word.

It is opt-in (`WUA_VM=1`) and REFUSES anything outside its first-cut subset -- closures,
table constructors, upvalues, varargs, `<close>`, repeat, goto, multi-assignment -- so
the AST evaluator handles those and stays the conformance oracle. Refusal is a compile
failure, not a guess: the chunk either runs on the new path with identical output or does
not use it.

Measured on

    local s=0 for i=1,10000000 do s=s+i end print(s)

    AST (unchanged path)   12.409 s
    bytecode VM             0.277 s    45x faster than the AST path
    PUC 5.4.8               0.048 s    the VM is now 5.8x behind ref, not 260x

Seven semantic checks (arithmetic incl. `//`/`^`, concat, while, if/else, two loops,
negative-step for) produce byte-identical output on both paths, and the green set still
passes with `WUA_VM=1` because unsupported chunks fall back.

Two bugs found by measuring rather than by reading:
  * integer literals are N_INT, not N_NUM -- the first compile attempt refused every
    program and the "speedup" was the AST path running twice;
  * FORPREP/FORLOOP offsets were patched in the wrong direction, so a 10M loop ran its
    body ONCE and returned 1. The fix is the PUC layout: FORPREP skips past the body when
    the loop cannot run, FORLOOP jumps back to the body start while it continues.

What is left before this is the default path: function compilation (so `call`, `method`
and `closure` in tests/bench.lua get the same treatment), upvalues, table/field access
(needed by nearly every real chunk), then inline caches for globals.

## 222: tables and field access on the VM -- 200k-write/200k-read 0.513 s -> 0.044 s

`newtable`, `getfield`/`getfieldk`, `setfield`/`setfieldk` added to the bytecode, so an
indexed assignment and read no longer need the AST. Positional items in a constructor are
numbered 1,2,3,... independently of keyed fields, the same rule the AST evaluator
documents (a keyed field must not shift every later item).

Measured, `t={} ; for i=1,200000 do t[i]=i end ; sum reads`:

    AST      0.513 s
    VM       0.044 s    11.7x
    PUC      0.013 s    the VM is now 3.4x behind ref (was 39x)

Five constructor/index checks (`t[i]` write+read, `{a=1,b=2,c='x'}`, a computed key,
`{1,2,3}` with `#t`, a nested constructor reading `t.x`) are identical on all three of
AST, VM and PUC 5.4.8.

Next: compile function bodies. That needs a closure kind for VM protos (the AST's
"function" value carries an `ex*` node, a VM proto does not), and upvalues still have to
be refused until cells exist -- a nested function that touches an enclosing local must
fall back.

## 223: functions compile -- 1M calls 4.733 s -> 0.118 s (40x)

`N_FUNC` (expression), `N_LOCALFUNC` and `N_FUNCSTAT` now produce nested protos and a
`CLOSURE` instruction. Rather than invent a value kind, a bytecode closure is an ordinary
`wb_lv_func` with `bc` set: `type(f)` stays "function", and the call path
(`call_lua_results_inner`) runs the VM when `bc` is non-NULL and the AST otherwise. Both
paths stay live on every call site.

Upvalue detection falls out of the design rather than needing new code: the child compiler
starts with an EMPTY local scope, so a name that is a local of the enclosing function has a
declaration id but no slot in the child -- unrecognised, refused, chunk runs on the AST.
That is why `closure` in tests/bench.lua still takes the slow path and `upvalue` cannot
silently get wrong semantics.

Measured, `local function f(x) return x+1 end; for i=1,1000000 do s=f(s) end`:

    AST      4.733 s
    VM       0.118 s    40x
    PUC      0.024 s    now 4.9x behind ref (was 371x)

Six call/func checks identical on AST, VM and PUC: a closure local, a global function,
`type(g)` on a VM closure, an early return inside `if`, a local inside the callee, and a
call in a loop body.

## 224: method calls and short-circuit operators on the VM -- 27.7x on the method bench

`o:m(args)` compiles to: method in R[base], `self` in R[base+1], arguments from R[base+2]
-- one contiguous argument vector for BC_CALL. The parser hands the compiler an N_INDEX
node (`INDEX(o,"m")`), not a name, which is why the first attempt refused it.

`and`/`or` are short-circuiting: the left value stays in the destination register and the
right side overwrites it only after a conditional jump over it.

Measured, `function o:m(x) return x+1 end` called 300k times:

    AST      1.355 s
    VM       0.049 s    27.7x
    PUC      0.011 s    now 4.5x behind ref (was 340x)

Eight checks identical on AST, VM and PUC (method with an argument, `self` field read, a
dotted `function t.f`, `self` mutation across two calls, `a and b or c` with nil and with a
value, `x or error(...)` not evaluating the right side, function in a loop).

One real bug found by the three-way check: the object register sat BETWEEN `self` and the
arguments, so the callee received the table as its first argument ("attempt to perform
arithmetic on a table value"). The object is now computed above the argument vector and its
register is reused for the first argument once `self` has been copied.

Green set: 11 files pass with WUA_VM=1. `tests/bench.lua` still takes the AST path as a
whole, and the reason is worth recording: its closures capture `n` from the enclosing
benchmark function, so the chunk needs UPVALUES -- which is the next step, and the one item
122 / cells is about.

## 225: upvalues on the VM -- boxes keyed by declaration, captured per iteration

A local whose name appears inside a nested function becomes a CELL (a heap box):
`NEWCELL` copies the register into a fresh box at the declaration site, and both the
parent and the child reach it through `GETCELL`/`SETCELL` and `GETUPVAL`/`SETUPVAL`. The
child's capture plan is recorded on the proto as `(instack, cell index)` pairs, filled from
the creating frame's cell array.

Because the box is created where the declaration executes, a local declared inside a loop
body is boxed PER ITERATION -- which is Lua's per-iteration upvalue, not an approximation of
it. `for i=1,5, fs[i]=function() return i end` yields 1,2,3,4,5.

The numeric `for` needed its own correction for the same reason: FORLOOP owns registers
a..a+2, so the VISIBLE loop variable is a separate register (a+3) refreshed each iteration.
Without it `for i=1,3 do n=n+i i=i*10 end` added only 1 and then exited, because the body's
assignment to `i` had written the loop counter.

Measured:

    upvalue  1M calls mutating an upvalue   4.606 s -> 0.129 s   35.7x   (PUC 0.020, 6.5x)
    closure  100k closures + 100k calls     1.160 s -> 0.049 s   23.7x   (PUC 0.025, 2.0x)

Sixteen checks identical on AST, VM and PUC 5.4.8 (upvalue mutation in a loop, a counter
closure returning na/nb/nc, per-iteration capture, capture-then-reassign, capture a table,
two calls sharing an upvalue, loop-variable mutation, nested arithmetic). Green set 12/12
with WUA_VM=1.

NOTE ON THE RECOVERY: this turn began by restoring `src/wb_lv_bc.c` from HEAD. A slice edit
had deleted the definitions of `expr`, `addkid` and `block` while leaving their forward
declarations, so the tree did not build. Restoring from HEAD and re-applying the upvalue
patches in labelled steps (each asserting its anchor) rebuilt it; the second crash
(`0xC0000005` in `collect_nested`) was a blind `e1/e2/e3` descent over N_LOCAL, whose
`list[]` is never set. Both are recorded because both are the same lesson: an anchor that
silently matches a superset deletes code without saying so.

## 226: two cheap VM wins found by measurement, and one silent-wrong-answer bug

Found by looking at the code with "what does every call actually cost?" in mind:

  * `wb_lv_bc_run` cleared the WHOLE 256-register frame plus the cell array on every
    invocation -- 6 KB of stores per call. Now it clears only `maxregs` registers and
    `ncells` cells. Measured (min of 3): upvalue bench 1.87x, method 1.48x, calls 1.29x.
  * VM->VM calls went through `wb_lv_call_value`, which allocates a result vector and
    pushes onto the value stack for every call. A bytecode callee needs neither: BC_CALL
    now calls `wb_lv_bc_run` directly when the callee is a bytecode closure. Measured:
    calls 1.48x, upvalues 1.45x, methods 1.25x.

Aggregate: `tests/bench.lua` -- which now compiles fully -- goes from **16.62 s on the AST
to 0.43 s on the VM (38.7x), against PUC at 0.15 s (2.9x behind)**. Per bench, min of 3:
calls 0.052 s vs PUC 0.018 (2.9x), upvalues 0.045 vs 0.017 (2.6x), methods 0.028 vs 0.011
(2.5x), closures 0.040 vs 0.021 (1.9x).

And a bug the official suite caught, which is exactly why it is run with WUA_VM=1: gengc.lua
failed with "attempt to call a nil value". The cause was not the suite -- it was
`local _, f = coroutine.resume(co)`: the compiler took ONE value from a multi-value call and
filled the second local with nil. A silent wrong answer, the worst failure mode. The compiler
now refuses `local a, b = f()` (and `return f()`) instead of truncating, so those chunks run on
the AST. Green set 19/19 with WUA_VM=1.

## 227: counting instead of guessing -- 62.7x on the whole bench, 2.71x behind PUC

Added `WUA_BCPROF=1` (opcode histogram, ~20 lines, left in). On the 10M numeric loop:
GETLOCAL 33.3%, MOVE 16.7%, SETLOCAL 16.7%, ADD 16.7% -- two thirds of executed instructions
were shuffling registers for a three-register add.

Two changes fell straight out of that:

  * operands read IN PLACE when they are plain locals (a local IS a register), so
    `s = s + i` is one ADD instead of GETLOCAL/GETLOCAL/ADD/SETLOCAL -- loop 1.40x;
  * integer fast paths in ADD/SUB/MUL via __builtin_*_overflow, falling back to
    wb_lv_arith only on overflow/mixed types -- loop 2.06x, upvalues 1.61x, calls 1.55x,
    methods 1.20x.

`tests/bench.lua`: AST 16.52 s -> VM 0.26 s (62.7x), PUC 0.10 s, so 2.71x behind ref on the
aggregate. Green set 19/19 with WUA_VM=1.

`docs/lilypads.md` records the method (devil's advocate, the implementation chain
PUC -> LuaJIT -> Luau -> Ravi -> CPython -> Cacao/Self, one measured step at a time) and the
pads left, ranked: inline caches for globals/fields (Luau's portable C interpreter matches
LuaJIT's assembly interpreter on some workloads, and ICs are how), superinstructions (Cacao
up to 4x), immediate forms + constant folding, then dispatch experiments last -- CPython's
tail-call 10-15% headline was largely an LLVM 19 artefact (nelhage), the honest gain being
1-5%.

## 228: inline caches for globals and fields -- 1.56x, and a bug that could hang

P5 from docs/lilypads.md. Tables carry a `ver` counter bumped on every write and on a
metatable change; `GETGLOBAL`/`GETFIELDK` each own a monomorphic cache slot
(table, version, value) on the proto. A hit is two compares and a copy; a miss is the
normal lookup plus a refill. Tables with a metatable are never cached, so `__index` cannot
be bypassed.

Measured (min of 3): global-call loop 0.050 s -> 0.032 s (1.56x, now 2.0x behind PUC),
field+call loop likewise. Benchmarks that were already local-heavy (call, loop, method,
table) are unchanged, which is the expected shape: an IC only pays where a name is looked
up.

AND the bug the new benchmark found: `s = s + math.floor(o.a) + math.abs(o.a)` hung. The
in-place operand rewrite restored the register high-water mark with `min(a,b)`, and `a` can
be a LOCAL slot number, so a local index was recycled as a temporary and the loop counter
was overwritten -- an infinite loop, in committed code, from a change that made everything
else faster. N_BINOP and N_INDEX now save the mark before the operands and restore it after
(`t0 + (dest >= 0 ? 0 : 1)`).

Recorded because it is the exact failure mode this project keeps meeting: a speed change
that is silent, plausible, and wrong, caught only because a benchmark exercised a shape the
old ones did not. `tests/bench.lua` gains `global` and `field` cases for it.

## 229: generic for, multi-value results, line tracking -- and the registers were never GC roots

P10 (coverage) landed as three connected pieces:

  * `BC_CALL` with a result count, so a call can expand into N registers; `expr_multi`
    implements Lua's "last expression expands" rule for `local a, b = f()` and for the
    generic-for explist.
  * generic `for`: the iterator triple (f, s, control) lives in registers, each iteration
    copies it into a call block, calls for `nlist` results, breaks when the first is nil,
    rebinds the loop variables and jumps back. `for k,v in pairs/ipairs(...)` now runs on
    the VM -- measured 0.515 s -> 0.055 s (9.4x, PUC 0.012, so 4.6x behind).
  * per-instruction line numbers (4 bytes per instruction) and a `WUA_BCDUMP=1`
    disassembler. Line tracking is what turned `gengc.lua:0` into `gengc.lua:122` and made
    the next bug findable in one look.

AND that bug was serious: **the VM's register file was not a GC root**. Registers hold Lua
values across instruction boundaries and a call can trigger a collection, so the collector
could free a table that was still in a register -- a dangling pointer in the fast path. The
register file and closure boxes are now published to the collector as a linked list of
frames (`wb_lv_vmroot`, one node on the C stack per invocation) and marked as roots.

The measurable effect is not speed but the suite: `gengc.lua` failed an assertion about a
weak table being cleared, and with the roots in place it passes **on the VM path**. Green
set 18/18 with WUA_VM=1, `tests/bench.lua` 19.53 s AST -> 0.35 s VM (55.8x), PUC 0.14 s
(2.55x behind).

Two bugs found by the disassembly, both now recorded in the code: the generic-for loop wrote
the first result into the STATE register instead of the CONTROL register (so `next` got a
string and said "bad argument #1 to 'next'"), and register numbering had to keep the triple
and the call block disjoint.

## 230: repeat/until and break on the VM; per-function compilation measured (and gated)

`repeat ... until` is compiled with the condition INSIDE the body's scope (the body is
emitted inline, not through `block()`, because the condition can see the body's locals), and
`break` is a jump collected per loop and patched at the loop's end -- so a break inside an
if-block inside a nested loop closes the right loop. Seven checks (repeat with the condition
reading a body local, break in for-num/for-in/while/nested-for, repeat with a `#t` condition)
are identical on AST, VM and PUC.

Also tried: compile each FUNCTION body from the AST path, so a file with varargs at the top
level still gets its hot functions on the VM. It works and it is fast where it works --
sort.lua 7.88 s -> 3.99 s (1.98x) -- but constructs.lua goes from 122 s to more than 280 s,
so it is behind `WUA_VM_FUNCS=1` and off by default until that regression is explained.

Two things learned from it, both worth keeping:

  * Compiling per CLOSURE CREATION is a trap: constructs.lua creates closures in loops, and
    the first version recompiled the same body on every creation, turning 122 s into an
    unfinished run. The compiled proto is now cached on the AST node
    (`bcp`/`bcstate`), and `espawn_at` memsets every node it hands out, so a recycled node
    can never carry a stale proto.
  * A hang is not automatically the new code's fault, but it is always the new code's problem
    to explain. The constructs.lua regression is unexplained and recorded as such rather than
    waved through as "the suite is heavy".

## 231: the constructs.lua "regression" was a silent miscompile -- every block-else was dropped

Item 230 recorded constructs.lua going from 122 s to >280 s under WUA_VM_FUNCS and called it
unexplained. It is explained, and it was not slowness: `if C then A else B end` was compiled
WITHOUT the else branch whenever the else was a block (the guard tested
`e->e3->t != N_BLOCK`), so `if i>0 then i=i-1 else return end` never returned and
constructs.lua's `while 1 do ... end` looped forever.

Found with a new tool rather than by reading: `WUA_VMPROBE=N` prints the enclosing proto and
source line every N instructions. The last samples before the kill said `VMPROBE f:206`,
`:207`, `:208` -- exactly the `while 1 do if i>0 then i=i-1; else return; end end` helper.
Sampling turned "somewhere in a 900-line file" into one line of code in eight seconds.

The else branch is now compiled whenever `e->e3` exists, with elseif chains
(`e->list[2i]`, `e->list[2i+1]`) supported and every branch's exit jump patched at the end.
Measured: constructs.lua 118.04 s on WUA_VM_FUNCS=1 vs 122.22 s on the AST -- the ">280 s
regression" is gone entirely.

That also means earlier evidence was luckier than it looked: `if x>5 then print('big') else
print('small') end` printed "big" because the condition was TRUE; the else branch was never
compiled and nothing noticed. Five new checks (else-only, elseif chains, else inside a loop,
if/elseif/else returning strings, mixed parity loop) now pass on AST, VM and PUC.

Suite state after the fix: green 18/18 with WUA_VM=1; the six long-standing failures
(files 443, calls 405, closure 266, goto 203, coroutine 218, cstack 108) fail at exactly the
same lines under WUA_VM_FUNCS=1, so the hybrid path introduces no new divergence -- those are
the AST-level item-122/cells gaps, not VM bugs.

## 232: debug.upvalue* now real for VM closures; the three identity failures are cell-bound

`debug.upvalueid` returned a synthesised (scope, name, decl) identity and
`debug.upvaluejoin` was a documented no-op, so closure.lua:266, goto.lua:203 and calls.lua:405
failed on upvalue IDENTITY. Bytecode closures have real boxes, so those two now use them:

  * `upvalueid` on a compiled closure returns the box address -- two closures that captured
    the same declaration share it, and a block that runs twice gets two;
  * `upvaluejoin` on two compiled closures REBINDS the box (f1->upvals[i] = f2->upvals[j]),
    which is genuine sharing, and raises "invalid upvalue index" for bad indices so
    `assert(not pcall(...))` holds;
  * `setupvalue` on a compiled closure writes through the box.

Measured: no change at those three lines. The reason is the useful part -- those tests'
closures capture upvalues, and a function whose nested function captures an enclosing local
is REFUSED by the compiler (that refusal is what keeps semantics honest), so the closures are
AST closures and never see a box. The probe `local function mk() local n=1 return function()
n=n+1 ... end, function() return n end end` prints identical results on AST, VM, WUA_VM_FUNCS
and PUC, so the box model itself is right where it is used.

Conclusion, recorded so it is not re-litigated: closure.lua:266, goto.lua:203 and
calls.lua:405 are blocked on item 122 -- cells in the AST -- not on debug plumbing and not on
the VM. That is the next piece of structural work, and the VM has already proven the design
(box per declaration, created where the declaration executes, captured per iteration).

Green 18/18 with WUA_VM=1 after the change.

## 233: cells in the AST, attempt 1 -- implemented, measured, reverted

Started item 122 for real, mirroring what the VM already does: `env` gains a `cellmap`
(name -> index) and `boxv` (the boxes), `env_get`/`env_set`/`env_assign` prefer a box when one
exists, `N_FUNC` boxes every captured name at closure creation and records
`(owner env, box index, box)` per upvalue, and `debug.upvalueid`/`setupvalue`/`upvaluejoin`
use those boxes.

Measured immediately, on the four files that need it:

    closure.lua     :266 -> :20      REGRESSION ("attempt to index a nil value (upvalue 'B')")
    goto.lua        :203 -> :194     progress
    calls.lua       :405 -> :405     unchanged
    coroutine.lua   :218 -> :218     unchanged

Reverted (`git checkout -- src/`), tree green. Two design flaws found, both recorded here
because they are what the next attempt must get right:

  1. **A boxed name stops being present in `e->t`.** Ownership tests that ask "is this name
     declared here?" by looking up `e->t` therefore stop finding boxed variables, and the box
     gets created in the wrong scope with a nil initial value -- exactly the closure.lua:20
     failure, where the upvalue `B` was boxed from a scope that did not hold it. Every
     presence test (`env_owner_of`, the const check, `debug.upvalueid`'s walk) must consult
     `cellmap` as well as `t`.
  2. **Per-iteration scopes must reset their boxes.** closure.lua builds 1000 closures over
     `local y` inside a loop body; if the body's env is reused (it is -- `c->reused`), every
     iteration's closure would share one box instead of getting its own. The env-reuse path
     must clear `cellmap`/`boxv`, which is the AST equivalent of the VM creating its cell
     where the declaration executes.

The VM remains the reference for the design: box per declaration, created where the
declaration executes, per-iteration freshness. The AST lacks the VM's compile-time knowledge
of which local is captured, so attempt 2 should use the parser's declaration ids (item 213,
219) to decide boxing statically instead of boxing lazily when a closure happens to be
created.

## 234: cells attempt 2 -- the presence fix carries it further, then a wrong-env box

Attempt 2 kept attempt 1's design and fixed the flaw that mattered most: a boxed name now
leaves a PRESENCE MARKER in `e->t`, and every ownership test consults `cellmap` as well as
`t` (`env_owner_of` is cell-aware). Box seeding also converts the marker back to a real nil,
and `env_set` does the same on the box path.

Measured (unchanged files, only src/ modified):

    closure.lua     :266 -> :191   much further, new failure
    goto.lua        :203 -> :203
    calls.lua       :405 -> :405
    coroutine.lua   :218 -> :218

The new failure is precise: `closure.lua:191: attempt to perform arithmetic on a table value
(upvalue 'x')` -- `x` is PARAMETER of `f`, so the box for a parameter was seeded from the
wrong scope (or with the marker itself) and held a table. Two candidate causes, both
recorded because both need checking next time:

  * parameter installation probably writes the frame env's table directly rather than through
    `env_set`, so a box created for a parameter can be seeded from a DIFFERENT scope in the
    chain -- `env_owner_of`'s `decl >= 0` branch SKIPS scopes whose recorded declaration id
    does not match, and parameters have no declaration id, so it can walk past the frame that
    actually holds the value;
  * every writer of a scope's table must be audited for box awareness, not just
    `env_set`/`env_assign`/`env_get`: a single direct `wb_lv_table_set` on a boxed name makes
    the box stale and the scope inconsistent.

Reverted again (`git checkout -- src/`), tree green. The lesson from two attempts is now
sharp enough to change the approach rather than retry it: boxing cannot be introduced lazily
at closure creation and discovered by name. It has to be decided where the DECLARATION runs
-- `N_LOCAL`, parameter installation, loop control -- using the parser's declaration ids
(items 213/219), exactly as the bytecode compiler does it, with the box created at that
moment so per-iteration freshness is automatic.

## 235: cells attempt 3 -- static marking works, but params need boxes too

Attempt 3 did what 233/234 said to do: decide boxing at DECLARATION time, statically.

  * the parser keeps `declnode[]` (declaration id -> the node that declares it):
    `N_LOCAL`, the `N_FUNC` node for parameters, `N_FORNUM`/`N_FORIN` for control
    variables;
  * at the end of a chunk it walks `P->ups[f].decl[]` -- the parser's own record of every
    upvalue, already used for `debug.upvalueid` -- and marks each declaring node
    (`op |= 2` for statements, a bit per parameter on the function node);
  * `N_LOCAL` boxes a marked declaration right where it runs, so a loop body's local gets a
    fresh box per iteration instead of sharing one.

Measured:

    closure.lua     :191  "attempt to perform arithmetic on a nil value (upvalue 'x')"
    goto.lua        :203  unchanged
    calls.lua       :405  unchanged
    coroutine.lua   :218  unchanged

The marker-leak regression from 234 is GONE (`table value` -> `nil value`), which confirms
the presence-marker half is right. What remains is that `x` in closure.lua is a PARAMETER:
marking the parameter on the function node is inert until parameter installation boxes it,
and the marking itself currently writes into the function node's `i` field -- which the
evaluator already uses -- so the mark and the field collide.

Reverted (`git checkout -- src/`), tree green. Attempt 4 is now a short, concrete list:
box parameters at installation using the per-parameter bits (stored somewhere that is not
`i`), box `N_FORNUM`/`N_FORIN` control variables at loop entry, and route
`debug.upvalueid`/`setupvalue`/`upvaluejoin` through the boxes. The parser side -- the part
that decides WHAT to box -- is designed and measured, and can be lifted back verbatim.

## 236: cells attempt 4 LANDS -- closure.lua :266 -> :193, green still 18/18

Attempt 4 completed the design 233/234/235 built up to:

  * parser marks what is captured: `declnode[]` maps a declaration id to the node that
    declares it (N_LOCAL, the N_FUNC node for parameters, N_FORNUM/N_FORIN for control
    variables), and at end of chunk every id in `P->ups[f].decl[]` marks its node --
    `op |= 2` for statements, `pmask` (a NEW ex field, not `i`, which attempt 3 collided
    with) for parameters;
  * `N_LOCAL` boxes a marked declaration where it runs (fresh box per iteration);
  * parameter installation boxes masked parameters from `fn->parammask`;
  * a scope SNAPSHOT (the `reused` copy a closure takes) now shares `cellmap`/`boxv`
    instead of copying the table -- a boxed name keeps only a presence marker in `t`, so
    copying the table alone handed the closure a marker instead of the variable's value.

Measured: closure.lua fails at :193 now, not :266 -- the whole upvalue-identity block
(:253-:265) passes, including `debug.upvalueid` equality across sibling closures. Green set
18/18 with WUA_VM=1 after the change.

The remaining failure is the `repeat ... until i > 10 or a[i]() ~= x` test: closures capture
a fresh `x` per iteration (works) and must SHARE the outer `i` (the write `i = x+1` from
inside a closure has to be visible outside). So one more sharing path is missing -- most
likely a second snapshot/copy site that still hands out a bare table. That is the next
concrete step, and it is a single mechanism rather than a redesign, because the boxes exist
and the identity tests already pass.

## 237: the last sharing path -- isolated, measured, and a rejected fix

Item 236 left closure.lua at :193. Isolated the failure with a probe (closure.lua's own
lines 1-192 plus prints, so the file's accumulated state is present):

    i    ours 11   ref 11      agreed
    a[1]() ours 11 ref 1       DIVERGES
    a[3]() ours 11 ref 3       DIVERGES
    i    ours 12   ref 4       DIVERGES

So every closure in `a` reads the SAME `x` -- the last one. The same snippet standalone
agrees with PUC, so the difference is the accumulated scope: by line 187 an earlier `x`
exists at chunk level, `local a = {}` CLASHES and the shadow-env path is taken, and the
repeat body then re-fills one env across iterations.

The fix that follows from that is per-iteration boxes: a DECLARATION must allocate a NEW box
every time it executes (`env_box_new`) instead of reusing the scope's previous box, and a
closure must PIN the boxes that existed when it was created (copy the map and the pointer
array into its snapshot) rather than sharing the live map.

Implemented both. Measured: closure.lua went BACKWARDS to :191 (`arithmetic on a nil value
(upvalue 'x')`) -- pinning the boxes and allocating fresh ones interact badly, because a
parameter's box is created at install time in the frame env and the pin then captures a map
that no longer matches the frame the code later writes through.

Reverted to the committed state (:193). Recorded conclusion: the two halves cannot be fixed
independently -- fresh boxes need closures to hold the box POINTERS themselves (a
`fn->upbox[]`-style capture, as the VM's `upvals` array does), with reads inside the closure
going through them, instead of relying on copying a scope's `cellmap`. That is the next
attempt's shape, and the VM is again the reference implementation.

## 238: how other implementations solve this (research), and what it says about 236/237

Read the canonical sources rather than continuing to guess:

  * **PUC Lua** (`lfunc.c`, `luaF_findupval`/`luaF_close`): an upvalue is a heap object
    that points INTO THE STACK while its variable is live ("open"), and is CLOSED -- the
    value is copied into the upvalue -- when the block exits. Every block exit calls
    `luaF_close`, and that is exactly what makes a loop body's captured local per-iteration.
  * **gopher-lua** (`function.go`): the same model spelled out in Go --
    `Upvalue{ reg *registry, index int, value LValue, closed bool }`; while open, reads and
    writes go through the register, and `Close()` copies the value out.
  * **Luau** (performance notes, "Optimized upvalue storage"): upvalues are GC objects that
    point at the thread's stack, or hold the value inline once closed; Luau removes PUC's
    extra indirection by storing the value inside the upvalue when closed.

The shared rule our AST never had: **capture is positional and closing is a scope-exit
operation.** The closure does not look its upvalue up BY NAME in the enclosing scope at call
time (which is what our env chain does); it holds a direct pointer/reference, and the scope
closes that reference when it dies.

Applied the parts that fit and measured each:

  * close cells when a REUSED scope exits (PUC's `luaF_close` analogue); closing on every
    scope exit -- not just reused ones -- broke four files (closure :155, calls :241,
    coroutine :110), because a scope that is still referenced by a closure must keep its
    map;
  * with per-iteration boxes + pinned closure pointers + close-on-reuse, closure.lua still
    sits at :191 (`nil value (upvalue 'x')`, a PARAMETER), which is where it was before.

So the remaining bug is not about closing at all -- it is that our upvalue ACCESS is
name-based: `env_get` walks the chain and finds `x` wherever it happens to live, including a
later `local x` at chunk level, instead of going to the closure's own captured slot. PUC,
gopher-lua and Luau all address upvalues positionally for exactly this reason.

Reverted to the committed :193 state. The next attempt's shape is now forced by the
reference implementations: give the AST closure a positional upvalue vector (name -> pinned
box) that `env_get`/`env_assign` consult FIRST for names the closure owns, before the scope
chain walk -- the VM's `GETUPVAL`/`SETUPVAL` is the same idea, and it already passes these
tests.

## 239: positional upvalues wired up; the pin walk still misses a parameter box

Attempt 7 implemented what 238's research prescribed:

  * `wb_lv_func` holds `upboxenv/upboxidx/upbox` -- the boxes it captured, by POSITION;
  * `N_NAME` resolves an upvalue by DECLARATION ID -> upvalue slot (`fn_upval_index`) and
    reads the pinned box directly, never walking the scope chain, so a later `local x` in an
    enclosing scope cannot be mistaken for the captured one;
  * declarations and parameters allocate a FRESH box per execution (`env_box_new`), and
    parameter installation now also records the parameter's declaration id (`note_decl`),
    which the pin walk needs to recognise the frame env as the owner.

Measured: closure.lua still fails at :191 (`nil value (upvalue 'x')`, a parameter);
goto.lua unchanged at :203; calls.lua improved 405 -> 403; coroutine.lua REGRESSED to
"cannot resume non-suspended coroutine".

Reverted to the committed :193 state. The wiring is right but the pin is not: for the
parameter case the walk must be landing on an owner env whose `cellmap` entry is missing, so
`env_box_get` creates a NEW box seeded from a presence marker (nil) instead of pinning the
box the parameter already has. That is a two-line diagnostic away -- print (env, name, hit,
bidx) inside the pin walk for the minimal `local function f(x) return function() return x end
end` case -- and it should be the FIRST thing the next attempt does, before writing any more
code. Attempts 233-239 have each ended by discovering that a mechanism I assumed was
connected was not; one print statement would have shown this one.

coroutine.lua's new failure is also worth noting: the positional path changes what a
coroutine's frames can see, and a resume state that used to limp along now fails differently
-- evidence that the change is not local, so it must be reverted (as it was) rather than
shipped half-connected.

## 240: positional upvalues LAND -- closure.lua :193 passes, and three bugs were behind it

Attempt 8, with the pin-walk print that 239 said to start with. The trace paid for itself
three times over:

  1. `PIN up=x decl=1 env=... declsGot=-99 hit=1 bidx=-1 cm=NULL` -- the walk claimed a
     match in a scope that had no declaration table at all. The fallback presence test
     (`v != nil || v.as.tab == L->nil_local`) matched almost any nil-valued table, so the pin
     landed on the WRONG scope and created a fresh box seeded from a presence marker (= nil).
     Fix: when a declaration id is known, only a `decls` id match counts.
  2. The per-iteration boxes seeded from `t[name]`, which holds only a presence MARKER once
     the name is boxed -- so the second execution of `local x = i` started nil. Fix: seed
     from the previous box's value when there is one.
  3. `env_set` ran BEFORE the box was created, so a declaration wrote into the PREVIOUS
     iteration's box -- the one a closure had already captured. Fix: create the box first,
     then install the value (locals and parameters alike).

Measured, exact:

    closure.lua repeat-until block:  i=11 a[1]()=1 a[3]()=3 i=4   (identical to PUC)
    closure.lua                  :193 passes, now fails at :266   (was :266 before attempt 4)
    calls.lua                    405 -> 403
    goto.lua                     :203 unchanged
    green set, AST path          18/18
    green set, WUA_VM=1          17/18 -- locals.lua now fails (see below)

This is the first time the upvalue machinery has moved closure.lua past the identity block
AND the repeat-until block at the same time. The design that got there is the one the
reference implementations use: a positional `upbox[]` per closure, boxes allocated by the
declaration that owns them, and writes also going through the positional slot.

REGRESSION, recorded rather than hidden: `locals.lua` fails under `WUA_VM=1` at :576
(`checktable`), which was green before this change. The AST path is 18/18 and the VM's own
path is untouched, so the interaction is on the hybrid boundary -- most likely a closure the
VM compiles calling a closure the AST evaluates, or the reverse, with two different notions
of where a captured local lives. That is the next thing to isolate.

## 241: the WUA_VM=1 locals.lua regression is a DANGLING NAME, not a VM disagreement

Isolated with a same-line-count probe (`assert(t1[i] == t2[i])` replaced by a print, so no
line shifts):

    locals.lua, AST path      rc 0
    locals.lua, WUA_VM=1      trace[2] = "return stderr"   expected "return close"

There is no "stderr" anywhere in locals.lua. The hook at :807 records `"return "..varname`,
so the engine reported the WRONG VARIABLE NAME: a name buffer that now contains a different
interned string. And `WUA_BCDBG=1` shows the chunk is REFUSED (`compile=0 ncode=-1`), so the
VM never executes a single instruction -- the only thing that changed is that
`wb_lv_bc_compile` walked the AST and interned strings, which advanced the GC.

Conclusion: local/parameter/upvalue names are held as raw `const char *` into the interned
string table, and are not rooted. When a collection runs between the moment the name is read
and the moment it is used, the slots are reused and a name silently becomes another string.
The VM=1 path did not break anything -- it just moved the collection earlier and exposed a
bug that leaks into the AST path whenever a GC lands in the wrong place.

That is a one-mechanism fix (root the name strings, or stop storing them as bare pointers and
copy from the declaration id at the point of use), and it is bigger than a patch: it touches
every place that keeps `e->name`, `fn->params[]`, `fn->upname[]`, `env` decl keys and the hook
name table.

No code shipped this step beyond the probe; the recorded state is 6fd38ed (AST 18/18,
closure.lua :193 passing, fails at :266).

## 242: CORRECTION to 241 -- not a dangling string; it is my box change, and the name is
##           debug.getinfo's call-site name

241 claimed unrooted interned names. That is WRONG and is retracted here: short strings live
in `L->buckets` inside the arena and are never swept (`nbuckets` appears only in
wb_lv_host.c's init), so a short identifier cannot dangle. Only long strings have a sweep.

The A/B that settles it:

    wua_cur.exe   (pre-change, commit 6fd38ed^)  locals.lua WUA_VM=1 -> rc 0
    wua_cell20.exe (positional upvalues)         locals.lua WUA_VM=1 -> rc 1 at :576

So the regression is mine, not pre-existing and not GC timing.

What actually differs: the failing check is

    local function hook (event) trace[#trace+1] = event .. " " .. debug.getinfo(2).name end
    ...
    checktable(trace, {"return sethook", "return close", "x", "return close", "return foo"})

Expected `close` (the __close metamethod's call-site name, what="metamethod"); we produce
`stderr`, a name that appears nowhere in locals.lua. So `debug.getinfo(2).name` is reading a
name from the wrong place -- most plausibly the frame's recorded call-site name was
overwritten, or the lookup indexes a name table whose layout my declaration-id bookkeeping
shifted (`note_decl` now also runs for parameters, which is a new write into `env->decls`).

Next step is narrow: read the `debug.getinfo` name path (`pending_name` / frame name) and
check whether it depends on `env->decls`/name indices that parameter note_decl shifted.

## 243: the wrong name is a REAL EXTRA CALL -- the engine writes to stderr inside __close

Instrumented `debug.getinfo`'s name selection (WUA_GIDBG) and ran the failing chunk. The
sequence of frame names at level 2, in order:

    GI level=2 idx=1 nm=pcall
    GI level=2 idx=1 nm=pcall
    GI level=2 idx=1 nm=pcall
    GI level=2 idx=1 nm=pcall
    GI level=2 idx=1 nm=stderr      <-- the hook records THIS one
    GI level=2 idx=1 nm=close

The test installs a "return" hook inside `__close` and expects the next return event to be
the closer itself (`nm=close`, what="metamethod"). Between the hook being installed and that
return, OUR ENGINE CALLED A FUNCTION WHOSE CALL-SITE NAME IS `stderr`. `nm` is read straight
from `L->fnames[idx]`, and no frame is ever pushed with the name "stderr" by the Lua code in
locals.lua -- so it is engine code calling something through a field named `stderr`.

The obvious candidate is our own error/warning writer: an error is being raised (and
swallowed) somewhere in this close path, our handler writes it to `io.stderr`, and the hook
observes that extra return. That makes the divergence a REAL BEHAVIOUR DIFFERENCE (an extra
internal call plus a swallowed error), not just a name lookup landing on the wrong slot --
the name was correct for the frame that returned, the frame itself should not exist.

That reframes the regression: something in the close/return path now raises an error it did
not before. The box change is what triggered it (A/B: pre-change binary passes, rc 0).

Instrumentation reverted; tree back to 840d74b. Next step: make that swallowed error visible
(the error printer is already gated -- print the message before it writes to stderr) and read
what it says; that names the actual fault instead of its symptom.

## 244: hook frames fixed -- debug.getinfo level semantics inside a hook

Root cause of 243 was simpler than a swallowed error: fire_hook pushed a SYNTHETIC frame
for the hook, and the hook is a real Lua function that pushes its own. So inside a hook there
were two frames where PUC has one, and `debug.getinfo(2)` named the synthetic one -- whose
name was whatever `pending_name` last pointed at. That is where a frame got called "stderr":
nothing was calling stderr, the slot was a leftover pending name.

Fix, matching PUC's luaD_hook (the hook runs as an ordinary call; there is no extra frame):

  * fire_hook / fire_line_hook no longer push a synthetic frame;
  * debug.getinfo's level base shifts by one inside a hook, so getinfo(1) is the hook itself
    and getinfo(2) is the function the hook fired for: `idx = nframes - (in_hook ? 0 : 1) - level`.

Measured: locals.lua AST rc 0 (passes), and the local trace matches PUC's
{"return sethook", "return close", "x", "return close", "return foo"}.

Still open, unchanged in nature: with `WUA_VM=1` locals.lua fails at :576 and the hook reports
a frame named "stderr" (verified by byte dump: 13 bytes `return stderr` vs 12 `return close`,
`rawequal` false -- a genuine content difference, not a print artifact). The chunk is REFUSED
by the VM in that run (`compile=0`), and the compile attempt has no visible side effect I can
find (bc_free is a no-op, no AST writes, allocation offset changes nothing), yet the run
diverges deterministically. That is now the single narrowest open defect in the suite: a
compile attempt that changes behaviour without running.

Green: AST 18/18. WUA_VM=1: 17/18 (locals.lua only).

## 245: the VM=1 divergence is GC-timing, and the frame stack is not the victim

Decisive experiment: prepend `collectgarbage("stop")` to the failing probe. With the
collector stopped, `WUA_VM=1` produces no mismatch at all -- the byte-level difference
(13 bytes `return stderr` vs 12 `return close`, `rawequal` false) disappears. So the compile
attempt changes the GC's LANDING POINT, and something live is being collected.

Two things ruled out, each measured rather than assumed:

  * the frame stack survives a collection: a nested-call probe with and without
    `collectgarbage()` reports the same `getinfo(1)`/`getinfo(2)` names (and reports real
    names where PUC reports nil);
  * the running function, the frame stack and the installed hook were NOT in the root set.
    They are now (gcmark marks L->cur_fn, L->frames[], L->hook_fn, L->cur_cf) -- a genuine
    hole: they are reachable only through L, so a collection inside a call could reclaim the
    closure that is executing. Marking them changed no measured result here, which means the
    victim is something else.

Next hypothesis, now the only one left standing: closure -> captured ENVIRONMENT is not
traversed by the marker. The env a closure captured is kept alive only by that closure
(`fn->defining`/`new_env`), and if gcmark does not walk it, a collection frees a scope whose
table a later name lookup reads -- exactly the shape of a frame named after a string that
exists nowhere in the script.

Green unchanged: AST 18/18, WUA_VM=1 17/18 (locals.lua :576).

## 246: closure.lua and goto.lua PASS -- cells gave upvaluejoin and upvalueid

With positional boxes in place, two debug features that had been documented as impossible
("Wua has no cells") became two lines each:

  * `debug.upvalueid(f, n)` now returns the BOX ADDRESS when the closure has one, so two
    closures that captured the same declaration report the same id -- and the id follows a
    join;
  * `debug.upvaluejoin(f1, n1, f2, n2)` REBINDS the box: f1's slot now points at f2's box,
    so writes are shared. Previously it was a documented no-op.

Measured, official suite (no venv, reference = PUC 5.4.8):

    closure.lua    PASS   (was failing at :266, and at :193 before item 240)
    goto.lua       PASS   (was failing at :203)
    constructs.lua PASS
    calls.lua      :403 (unchanged)
    db.lua         :25  (unchanged)

Green set: 19/19 of the tracked files on the AST path, now including closure.lua; goto.lua
makes 20 of the 33 files in the corpus directory pass. `WUA_VM=1`: 18/19, locals.lua :576
still the one GC-timing divergence (item 245).

## 247: FOUND -- the parser gave the first closure the CHUNK's function index

`note_name` records an upvalue into every function strictly inside its owner:
`for (f = owner+1; f <= fnid; f++) up_add(...)`. Function indices come from
`int myfn = P->nups < P->cups ? P->nups++ : -1;`, with `P->nups` starting at 0 -- so the
FIRST function parsed got index 0, which is the CHUNK's own id. For any closure created
directly in the chunk, `owner+1 .. fnid` was `1 .. 0`: empty. Every such closure got
`nup = 0`.

Consequences that all looked like separate bugs:

  * `debug.getupvalue(f, 1)` returned nil for an ordinary closure that plainly captures a
    local -- the engine believed it had no upvalues;
  * therefore `debug.setupvalue` had no slot to write (calls.lua:399), and the box-pinning
    code in N_FUNC never ran (`nup == 0`), so `fn->upbox` stayed NULL;
  * `debug.upvalueid` fell back to the (scope, name) key, which is why closure.lua's identity
    tests passed anyway -- the fallback happened to be right, and the box path was dead code.

Fix: reserve slot 0 for the chunk (`P.nups = 1`, array allocated at parse start).

Measured after the fix:

    orig   a   42           debug.getupvalue(f,1) now reports the name AND the value
    nup1   a   42           a dumped+loaded closure keeps its upvalue NAMES
    setup1 a   hi           debug.setupvalue returns the name and the write lands

Green set: 20/20 on the AST path (closure, goto, constructs included), 19/20 with WUA_VM=1
(locals.lua :576, the GC-timing divergence of item 245). No regressions.

Still open on calls.lua: after `load(string.dump(f), "", "b", nil)` the loaded closure's
upvalues must be NIL except the first (_ENV); ours restores the captured values (x() == 20
where PUC gives nil), which is what :399 asserts. That is the next concrete step.

## 248: load() gives a reloaded dump NIL cells -- calls.lua :403 passes

The undump path copied the original closure and nulled `defining`, but the closure's reads
had moved to `fn->upbox` (item 240), so the copy still pointed at the ORIGINAL boxes and a
reloaded function read the captured values (x() == 20 where :399 asserts nil).

Fix: on load of a dump, allocate FRESH NIL cells for every upvalue, `_ENV` seeded with the
globals table so the function can run at all; `upbox`/`upboxenv`/`upboxidx` are rebuilt from
scratch instead of copied.

Measured on calls.lua's own dump/undump block:

    x()        nil      (was 20)
    setup1     a  hi    setupvalue returns the NAME and the write lands
    x()        hi
    setup2     b  13
    x('set')   nil      a 20  b 30   -- the ORIGINAL closure untouched

calls.lua now fails later, at :415's "many upvalues" test: a chunk with 200 locals, where our
engine reports `global 'a9'` -- the 9th of 200 locals never became an upvalue of the returned
function, i.e. a scope/upvalue capacity limit below 200. That is the next concrete step.

Green: AST 20/20, WUA_VM=1 19/20 (locals :576).

## 249: the 200-upvalue test exposed a BOX MIXUP in a loop body (repro shrinking)

calls.lua's many-upvalues test fails as `global 'a9'`, but the standalone generator that
mirrors it fails differently and earlier:

    for k=1,8 do local nup = sizes[k] ... prog[#prog+1]=... end
    -> zz_many2.lua:4: attempt to index a number value (upvalue 'sizes')

Two things are wrong at once there: `prog` is not a table on the second pass, and the error
blames `sizes` for it -- so the NAME -> box mapping returned another declaration's box. The
smaller shapes are all correct (a table local read inside a numeric for, with and without a
closure capturing it, three variants, byte-identical to PUC), so the trigger needs the body's
declaration pattern (`local prog={}` plus several `local x` statements, second iteration).

Narrowed repro is the next step: strip zz_many2 until the first divergence, then read the
cellmap for that env. Not a capacity limit (item 248's guess) -- the chunk never even reaches
200 locals in the failing run.

State: tree at 8c1882c, green AST 20/20, WUA_VM=1 19/20.

## 250: `local` declarations were capped at EIGHT names -- calls.lua :475

The parser allocated `names`/`attrs` as fixed 8-entry arena arrays and did `if (nn < 8) { ... }`:
every name past the eighth was silently DROPPED. Lua allows 200 locals in one declaration.

Repro, minimal and external:

    local a1,...,a9 = 1,...,9   print(a9)      -> ours nil     PUC 9
    build 16 locals, return a closure summing them  -> ours "global 'a9'"   PUC 136

That single cap is what calls.lua's 200-upvalue test (and the generator mirroring it) was
hitting; item 249's "box mixup" was a misdiagnosis -- nothing was corrupt, nine names simply
never existed, and the engine's own locals in the calling loop were fine. The `nup = 3`/
`prog = number` readings were the *probe's* own locals being shifted by the dropped names in
the loaded chunk's declaration, not corruption.

Fix: grow `names`/`attrs` by doubling (arena arrays are copied, never realloc'd), and grow the
evaluator's inline `tmp[32]` value buffer to nvals+8 when a declaration is wider.

Measured: 8/16/32/60/64/100/150/200 locals all correct; calls.lua :415 passes and now fails at
:475, which is the handcrafted PUC binary-chunk header test -- our `string.dump` emits a
process-local blob by design (docs, item 190), so reading a real PUC bytecode chunk is a
documented gap, not a regression.

Green: 20/20 AST.

## 251: db.lua's line-hook tests need INSTRUCTION-level lines -- the VM has them

db.lua:25 (`wrong trace!!`) is `test(s, expected_lines)`: it hooks line events over a snippet
and compares the exact sequence. Measured scope with a non-asserting copy of the file (asserts
turned into prints): 55 line events, **3 mismatches**, then the count assert fails. The
mismatches are extra/merged events -- our AST fires line events at STATEMENTS, PUC fires them
per bytecode line entry, and those two tables are not the same shape.

The decisive measurement: run the same file with per-function compilation on.

    db.lua, AST               fails at :25   (wrong trace)
    db.lua, WUA_VM_FUNCS=1    fails at :104  << 79 lines further
    db.lua, WUA_VM=1          fails at :25   (chunk refused, so the AST runs)

So the VM's per-instruction `line` field already reproduces the line-event sequences the AST
cannot. db.lua is a VM-coverage problem, not a line-attribution puzzle -- the right work is to
widen what the VM compiles, not to hand-tune AST line events (which is what every previous
attempt at db.lua did).

:104 under the hybrid is a different item (`getinfo(1).name/namewhat == "f"/"local"` for a
function assigned to an existing local, inside a loop with breaks); the isolated shapes match
PUC, so it depends on carried state and needs the hybrid path traced.

Green unchanged: 20/20 AST.

## 252: the VM miscompiled RECURSIVE local functions (silent) -- now refused

    local function f(n) if n<=1 then return 1 end return n*f(n-1) end  print(f(5))

    AST    120        VM (WUA_VM=1)   "attempt to call a nil value" then nothing

The VM's upvalue capture is BY VALUE at closure creation (a register copy), and a recursive
binding is assigned AFTER the closure exists -- so the child captured nil and `f(...)` inside
it resolved to a global. Non-recursive captures look identical to by-reference, which is why
this survived several rounds: `local a=1; local function f(x) return x+a end` is correct.

Fix: `local function` whose body names the binding is REFUSED (a new `refs_name` scan), so the
chunk runs on the AST. The contract holds -- identical output or no VM path -- and 120 is back.

A crash worth recording: the first `refs_name` also walked `e->e3`/`e->e4`. Several node types
store small integers there cast to pointers, and every VM run of the corpus died with 0xC0000005
(math, sort, utf8, api, closure, goto...). Only e1/e2/lists/keys/names are walked now. Any AST
walk in the VM must treat e3/e4 as untrusted.

Equivalence check after the fix (AST vs WUA_VM=1, full stdout): only the known locals.lua :576
divergence remains; math/gc6/sort differ only in random-seed lines.

Next concrete step for the same class of bug: real cells for captured locals in the VM (the
parent currently writes captured locals with SETLOCAL, so a cell never receives the value), and
then recursion compiles instead of falling back.

## 253: recursion COMPILES now -- the closure value was never written into its cell

`declare` gives a captured local a cell (BC_NEWCELL), and every ordinary assignment writes the
cell (BC_SETCELL). The `local function` path did not: it emitted BC_CLOSURE into the register
and stopped, so the cell stayed nil, the child read nil for its own name, and `f(...)` inside
itself resolved to a global.

One instruction fixes it -- after BC_CLOSURE, if the binding is a cell, emit
`BC_SETCELL slot -> cell`. Measured:

    local function f(n) if n<=1 then return 1 end return n*f(n-1) end print(f(5))
    before: "attempt to call a nil value"    after: 120, and `BC: ran, unsupported=0`

So the refusal added in item 252 is gone (it was treating the symptom) and the scan that
caused the 0xC0000005 crash is deleted with it.

Equivalence sweep (AST vs WUA_VM=1, 20 files, full stdout): only the known `locals.lua:576`
divergence; math/gc6/sort differ only in random-seed/time lines.

`WUA_VM_FUNCS=1` (per-function compilation) is still not safe and stays opt-in -- measured
failures, which are the next work item:

    math.lua       crash (empty stderr)
    bitwise.lua    crash (empty stderr)
    nextvar.lua    :8   assertion failed
    literals.lua   :228 assertion failed

## 254: unwinding state the longjmp skipped (roots, value stack) + collector guard

Three real defects, each found by following the `WUA_VM_FUNCS=1` crashes with gdb:

  1. `L->vmroots` was a chain of `wb_lv_vmroot` nodes living on the VM's OWN STACK FRAME.
     `wb_lv_error` longjmps to a pcall catch, which skips the epilogue that unlinks the node,
     so the collector later walked a dead frame (`vr->n = 40053048`, `vr->r = 0x4`). The roots
     now live in `L` (`wb_lv_vmroot vmroots[64]`, `L->nvmroots`) and every catch saves/restores
     the count: no stack address can dangle.
  2. `wb_lv_pcall` restored `depth`, `eval_depth`, `nframes`, `envtop` and the chunk name after
     a longjmp, but NOT `L->sp`. The value stack is a GC root, so slots above the real top were
     still marked -- stale values from the abandoned frame passed to the marker.
  3. `gcadd` dereferenced any pointer whose tag said TABLE. A slot holding an integer with a
     TABLE tag (the VM's per-function path writes registers before initialising them) killed
     math.lua and bitwise.lua inside the collector; implausible pointers are skipped now.

Measured after all three: AST 20/20, `WUA_VM=1` 19/20 (locals.lua :576 only). `WUA_VM_FUNCS=1`
is 16/20 -> math and bitwise still crash (a register reaches the marker as a table-tagged
integer; the guard stops gcadd but the crash moved), nextvar.lua :8 and literals.lua :228 are
MISCOMPILES (wrong output, not crashes). Per-function compilation therefore stays opt-in, and
those four are the next work item on that path.

Meanwhile the default path's one open suite bug is unchanged: locals.lua :576 under
`WUA_VM=1`, proven GC-timing (item 245).

## 255: upvalues now CHAIN through nested functions (PUC's singlevaraux)

`resolve_upval` only looked at the immediate parent frame, so a closure nested two functions
deep could not reach a chunk local at all: the lookup failed and the WHOLE chunk was refused.
Implemented the recursive form -- if the parent does not hold the name as a local cell, the
parent resolves it as ITS upvalue and the child shares that cell (`instack = 0`), and
`BC_CLOSURE` now builds such an upvalue from `L->cur_fn->upvals[idx]` instead of requiring a
frame cell.

Measured: AST 20/20, `WUA_VM=1` 19/20 (locals.lua :576 only) -- no regressions.

And the measurement that matters for coverage: on the suite, **varargs are the blocker**, not
nesting. Refusal causes right now:

    sort.lua     N_VARARG at :15  (N_LOCALFUNC at :14 is the cascade)
    strings.lua  N_VARARG at :14
    closure.lua  N_NAME at :20 -> now resolved, next refusal is further in
    calls.lua    N_RETURN at :19
    db.lua       N_RETURN at :8
    goto.lua     N_GOTO at :47

Almost every official file defines at least one `function f(...)`, so VM coverage of the suite
needs VARARGS before anything else: a per-frame vararg region, a single-value `BC_VARARG`, and
a variable-arity call/return (`BC_VARARGS` + `BC_CALL` with nargs = -1) for `f(...)` / `return ...`.
That is the next work item, and it is the one that unlocks running the suite on the VM at all.

## 256: VARARGS in the VM -- the suite's #1 coverage blocker is gone

Implemented the whole vararg path, which nearly every official file needs:

  * a per-frame vararg area in the reserved top registers (`R[224..255]`, max 32; more is
    REFUSED rather than truncated), cleared and GC-rooted by extending the frame clear to the
    whole array only when the proto is vararg;
  * `BC_VARARG` (single value), `BC_VARARGS` (copy the area down to a register), `BC_CALLVAR`
    (`f(a, ...)`, with C selecting "the frame's varargs" or "the last call's result count"),
    `BC_CALLALL` (call and keep ALL results, count in `last_n`), `BC_RETVAR` (`return ...`,
    `return a, b`, `return a, b, ...`);
  * a VM callee that returns several values hands back one MULTI, and the AST caller now
    EXPANDS it (`print(f(...))` used to receive the MULTI object and print "(multi)").

Measured, all four shapes byte-identical to the AST and to PUC:

    f(...) return select("#", ...)          -> 3        3
    f(a,...) return a, select("#", ...)     -> 1  2     1  2
    g(...) return ...   print(g(7,8))       -> 7  8     7  8
    h(a,b) via w(...) = h(...)              -> 7        7

Three bugs found and fixed on the way, each by a wrong-output test rather than by reading:

  1. `RETVAR` appended the frame's varargs unconditionally, so `return a, b` inside a vararg
     function returned `a, b, ...` (5 values instead of 2);
  2. the emit helper's 4th argument is `c` and the 5th is `bx` -- I passed flags into `bx`
     twice, which silently turned the vararg flags off;
  3. `return ...` copied nothing: it read R[0..] instead of first running `BC_VARARGS`.

New refusal frontier for chunk-level compilation (measured, after varargs):

    sort.lua     N_TABLE at :23      strings.lua  N_INT at :304
    closure.lua  N_FUNC at :60       calls/db/pm  N_LOCALFUNC (:19/:8/:15)
    goto.lua     N_GOTO at :47       events.lua   N_FUNC at :97

Suite equivalence (AST vs `WUA_VM=1`, full stdout, 20 files): only locals.lua :576.

## 257: green 20/20 in BOTH modes -- and the two bugs that got there

Two compiler bugs, both found by making `bc_err` report only the FIRST refusal (it used to
record whatever node was touched last, so the trace blamed `N_INT` and `N_TABLE` for failures
several levels away):

  * `local a` with NO initialiser emitted LOADNIL but never called `declare`, so the name was
    never in the symbol table: every later `a = ...` resolved as an upvalue/global and refused
    the whole chunk. That was sort.lua:23 (`local x,y,z,a,n`) and a large share of the suite.
  * `return f()` (all results of a call) was refused. It now compiles to CALLALL + RETVAR with
    C == 2 ("append the last call's result count"). A method call in that position is still
    refused on purpose -- `self` insertion in the return path would need its own register
    layout, and refusing is cheap insurance against a miscompile.

Measured: **green suite 20/20 on the AST path AND 20/20 with `WUA_VM=1`** for the first time.
`locals.lua:576` -- the GC-timing divergence open since item 245 -- no longer reproduces; the
box/declare changes moved the allocation pattern that used to trigger it.

Next refusal frontier (measured): multiple assignment `x,y = unpack(a,10,10)` (sort.lua:36,
pm.lua:22), `return o:m()` (calls.lua:19), `N_GOTO` (goto.lua:47), and `N_INT` (db.lua:122).

## 258: multiple assignment, and the price of widening coverage

`a, b = 1, 2`, `a, b = unpack(t)`, `a, b = f()`, `t[1], b = 5, 6` now compile: every value is
evaluated into its own register FIRST, then the targets are written. Two things this exposed:

  * the old path also handled the `nt == nv` case by compiling and assigning one at a time, so
    `x, y = y, x` produced (2, 2) instead of (2, 1) -- a SILENT semantics bug that only the
    swap test caught. Multi-target assignments now always take the evaluate-all-first path.
  * the moment more of the suite compiled, three files went from "refused, ran on the AST" to
    "compiled and asserted": `sort.lua:16` (`local s, err = pcall(f, ...)`), `vararg.lua:7`
    (`{n = select('#', ...), ...}`) and `pm.lua:98`. Each was a construct the compiler
    silently mis-handled because it never previously got that far. All three are REFUSED now
    (vararg item in a constructor, vararg argument in a multi-value call, `local a,b = ...`),
    and the equivalence sweep is clean again.

Measured: **AST 20/20 and WUA_VM=1 20/20**, plus five hand-written multi-assignment shapes
byte-identical to the AST (swap, `= f()`, `= unpack(t)`, index target, globals).

The lesson worth keeping: every coverage increase must be followed by a per-file AST-vs-VM
output comparison, not just a pass/fail count -- the failures it produces look like assertions
in unrelated tests, and they are silent wrong answers under a green-looking run.

## 259: the VM's error messages now name variables like the AST

An AST-vs-VM stdout diff over the corpus (not just pass counts) found the VM's index errors
said `attempt to index a nil value` where the AST said `... (local 't')` / `... (field 'sub')`.

Fix: `bc_proto` keeps a register -> local-name table (`rname[]`, filled by `declare`), and the
field opcodes set `L->pending_name`/`pending_what` before calling `wb_lv_index`/`wb_lv_setindex`:

  * `GETFIELD`/`SETFIELD` (dynamic key): name the OBJECT when it is a known local;
  * `GETFIELDK`: the KEY, as a field (`t.sub.y` blames 'sub' -- what the AST does);
  * `SETFIELDK`: the object's local name when there is one, otherwise LEAVE the name the object
    expression just produced (clearing it made `t.sub.y = 1` blame 'y' instead of 'sub').

Two more bugs this shook out:

  * the object of an index target was always compiled into a fresh register, so `t.x = 1` lost
    the name of `t`; it is read IN PLACE when it is a plain local (also one MOVE cheaper);
  * collapsing the register high-water mark onto that in-place object slot overwrote a LIVE
    local -- `gengc.lua:36` failed with `attempt to index` until nextreg was restored to the
    value it had BEFORE the object expression.

Measured: `as3.lua` (error-message probe) is byte-identical between AST and VM; AST 20/20 and
`WUA_VM=1` 20/20.

## 260: `return o:m(...)` compiles -- with self in the argument vector

The return path refused method calls on purpose (item 257) because `self` insertion needs its
own register layout. Layout used: `fnr` = method, `fnr+1` = self, `fnr+2..` = arguments. The
object is evaluated into `fnr+1` (the only free slot at that moment) and stays there -- it IS
`self`, so no MOVE is emitted; `GETFIELDK fnr, fnr+1` fills the method, then `CALLALL` with
`1 + nargs` arguments and `RETVAR` appending the call's result count.

First attempt put the object at `fnr+1` and then allocated `self` at `fnr+2`, so the callee saw
`(obj, self)` as its arguments and `x+1` ran on nil -- caught by the method test, not by any
suite file.

Measured: `return o:m(5)` returns (5, 6) identically on AST and VM; three return shapes
(`f()`, `o:m()`, nested immediate call) identical; AST 20/20 and `WUA_VM=1` 20/20.
calls.lua still stops at :475 (the handcrafted PUC bytecode-header test -- documented gap).

## 261: goto/label: implemented, measured wrong, reverted -- and why coverage is not free

Wrote N_GOTO/N_LABEL for the VM (forward jumps recorded and patched when the label is
emitted, backward jumps emitted directly). Three hand-written cases were identical to the AST:

    ::top:: i=i+1 if i<3 then goto top end        3
    do goto skip end print("no") ::skip:: print("yes")   yes
    for i=1,3 do if i==2 then goto cont end ...   1 / 3 / done

`goto.lua` then failed at :48 -- `attempt to perform arithmetic on a string value` -- on the
label-in-the-middle-of-a-block shape (`goto l1; ::l2:: x = x + 1; goto l3; ::l1:: x = y`).
A jump that crosses a local's initialisation must land where that local holds the right value;
a plain JMP with no scope/register reconciliation does not do that. Rather than guess at the
missing piece, the construct is refused again: correctness first, and the VM contract ("same
output or no VM path") is only worth something if it is never violated.

Also measured and worth noting: `sort.lua` takes ~2 minutes, so a 120 s harness timeout reports
it as a FAILURE when it is only slow -- two "regressions" in this stretch were that artifact.

State: AST 20/20, `WUA_VM=1` 20/20 (longer timeout for sort).

## 262: `local a, b = f(x, ...)` compiles; setlist expansion is the next wall

`BC_CALLVAR` gained a third mode: C == 3 means "vararg tail AND the result count is in Bx", so
a multi-value call inside a vararg function (`local s, err = pcall(f, ...)`, the header of every
`checkerror`-style helper) now compiles. Verified against the AST with a pcall wrapper:
`false "boom"` / `true 7` identical.

That immediately let `sort.lua` and `pm.lua` compile further -- and they asserted, because the
next construct in line is a table constructor whose LAST positional item expands
(`x = {unpack(a)}`, sort.lua:26). `expr` compiles one value per item, so the constructor got
one element instead of `lim`. Refused for now (a `SETLIST` opcode that appends `last_n` values
is the missing piece; recorded as the next VM item).

Measured: AST 20/20 and `WUA_VM=1` 20/20.

## 263: SETLIST -- constructors whose last item expands

`{unpack(a)}`, `{f()}`, `{1, f()}`, `{f()}` with no results: the last positional item of a
table constructor expands to all of its values. The VM compiled one value per item, so
`x = {unpack(a)}` produced a 1-element table (sort.lua:26).

New opcode `BC_SETLIST` (A = table, B = first result register, Bx = 1-based start index) uses
the `last_n` count that `BC_CALLALL` leaves behind, and the constructor compiles a call in the
last positional slot as CALLALL + SETLIST.

Measured, all four shapes byte-identical to the AST:
`{unpack({1,2,3})}` -> 3,1,3 · `{f()}` -> 3,7,9 · `{1,f()}` -> 3,1,7,8 · `{f()}` with no
results -> 0.

AST 20/20 and `WUA_VM=1` 20/20.

## 264: SETLIST actually ran -- a stale refusal was shadowing it

Item 263's SETLIST code was unreachable: the OLD refusal for the same shape was still in the
file (an earlier replacement had matched only one of two copies), so every constructor with an
expanding tail was still refused and the "verified" shapes were passing on the AST. Removing
the stale block made SETLIST live: `BC: compile=1 ncode=24` for `{table.unpack(a)}`, and the
values are unchanged (`3 1 3`).

Chunks that now compile fully: gengc, gc6, **pm, sort** (4 of the 20 tracked files).
New refusal frontier, measured with the first-refusal fix in place:

    strings  N_INT:304    locals  N_BINOP:64   math  N_INT:824    nextvar N_TABLE:193
    attrib   N_NAME:198   events  N_TABLE:109  utf8  N_NAME:118   api    N_NAME:204
    vararg   N_STR:7      literals N_NAME:291  bitwise N_INT:10   tpack  N_INT:97
    tracegc  N_NAME:7     code    N_TABLE:90   closure N_OR:192   goto   N_GOTO:47

The lesson from this one belongs next to item 258's: a replacement that appears to apply may
have hit only one of two identical blocks, and the symptom is a feature that "works" because
the old refusal is still active. The first-refusal diagnostic caught it; before that, the
refusal list misnamed the cause.

AST 20/20 and `WUA_VM=1` 20/20.

## 265: `~x`, float literals, and the 200-result truncation

Three fixes, each found by a file that started compiling and then asserted:

  * **`~x` was not compilable** (only constant `~<int>` folded). Added `BC_BNOT`, backed by a
    shared `wb_lv_unary_bnot` so the AST and the VM use ONE definition of the operator
    (integers, integral floats, `__bnot`, and the error text).
  * **a float literal compiled to an INTEGER**: `local x = 2.0` had `math.type(x) == "integer"`
    and `1/-0.0` was `+inf` (strings.lua:326). Every N_NUM now goes through the constant pool;
    the immediate form is only for N_INT.
  * **`CALLALL` truncated at 200 results**: sort.lua's 2000-element `select(lim, unpack(a))`
    compared a chopped list. Results must fit before the vararg area (register 224) or the
    chunk bails out to the AST -- never a silent truncation.

Also: method calls in an argument tail and nested expanding calls (`print(select(2, unpack(a)))`)
are REFUSED rather than miscompiled; the nested case printed NOTHING before.

Measured: AST 20/20, `WUA_VM=1` 19/20 -- `pm.lua:98` is a known VM-only miscompile (it used to
be refused, so this is a coverage regression that will be narrowed next; the default AST path is
unaffected).

## 266: narrowing pm.lua under the VM -- the harness that works, and where it stops

`debug.getinfo(2,"l")` returns nil for VM frames, so the line of a failing `assert` cannot be
read from inside a wrapper. What DOES work: replace `assert` with a counting wrapper that writes
`debug.traceback` to stderr. Result: **ASSERTFAIL #52**, reported in the main chunk.

Counting `assert` occurrences in source order puts #52 at pm.lua:97 (`assert(f('', 'a?') == '')`),
but that line and its helpers (`f` = find + sub, empty pattern, `sub(s,1,0)`) are byte-identical
between AST and VM in isolation, so the count and the source order do not line up (asserts inside
earlier functions run too). The next step is a per-assert marker carrying its own source position
(the wrapper can take `debug.getinfo(2,"S").source`... which is also unavailable on VM frames, so
the marker has to be textual: insert an index argument in the source itself).

State: AST 20/20, WUA_VM=1 19/20 (pm the only failure).

## 267: pm.lua's failing assert IS :98, and it is STATE-dependent

Textual markers work where `debug.getinfo` does not: inserting `io.stderr:write("L<line>")`
before every single-line assert showed the run reaching the marker for line 98 and then failing
(the reported error line is that of the SHIFTED file, which is why the earlier wrapper pointed
nowhere useful).

pm.lua:98 is `assert(f('á', PU'á?') == 'á')` with the file's own `f` (find + sub) and `PU`
(reapply `?` per UTF-8 byte, then `.` -> utf8.charpattern). Copied verbatim into a fresh script
-- f, PU, and the assertion -- AST and VM agree exactly (`1 2`, `"á"`, `true`). So the
divergence needs state the file builds earlier: something before line 98 leaves the VM's copy of
a value or a local in a state the AST does not.

Next step is therefore a delta-search over the file: run pm.lua truncated at increasing
prefixes (with a closing `end`-free tail that still parses) until the divergence appears, then
bisect the last block. That is mechanical and cheap; it just needs the prefix harness.

State: AST 20/20, `WUA_VM=1` 19/20 (pm only). Tree at 1af0557 + this note.

## 268: numeric `for` -- an off-by-one skip, and the float loop heavy.lua needed

`FORPREP` skipped the body with `pc += BX + 1`. On entry pc already points PAST the FORPREP, so the
extra +1 landed ONE PAST the trailing `BC_RETURN`: the VM read past `p->code`, took the garbage
word as an opcode, indexed the computed-goto table out of range and died in the handler for
opcode 96 (heavy.lua, 0xC0000005 at `L_SETLOCAL`). Any empty numeric range (`for i=5,1`) took that
path, so this was latent everywhere, not a heavy.lua quirk.

The same instruction also refused any loop whose limit is not an integer (`for i = 1, math.huge`,
heavy.lua's `toomanyidx`). FORPREP/FORLOOP now implement PUC's rule: an integer loop only when
init, limit AND step are all integers (a string reading as an integer counts), otherwise all three
become floats and FORLOOP switches on the control register's type.

Two safety nets added while finding it:
  * NEXT() bounds-checks `pc` and bails to the AST instead of indexing the dispatch table out of
    range -- a runaway is now a fallback, never a crash;
  * `wb_lv_bc_run` counts `L->depth` (the AST's own limit) so Lua->Lua recursion in the VM reports
    "stack overflow" instead of writing past the C stack guard page. Each VM frame costs real C
    stack (~10 KB); that divergence from PUC is the reason the limit exists.

Measured: deep recursion (`pcall(f, 100000)`) reports the same `stack overflow` on both paths.
heavy.lua no longer crashes; it falls back to the AST and completes (184 s -- it is a stress test
that allocates until `not enough memory`). AST 20/20, `WUA_VM=1` 19/20 (pm only).

## 269: multi-value returns -- four distinct defects, one still open

What the `range()` family in pm.lua exposed, in the order they were found:

1. **`local a = f(x, g())` stored a MULTI.** The fast VM->VM call path (BC_CALLVAR) put the
   callee's MULTI straight into the destination register; `print(a)` said `(multi)`. Now unpacked
   with `vm_unpack(r, &R[a], 1)`. (`zz_w1`/`zz_v4` were the minimals: `local a = f("á", PU"á?")`.)
2. **`return i, range(i+1, j)` dropped the expansion** -- the "several values" branch compiled the
   trailing call with a single result, so a 128-deep chain returned 2 values. RETVAR now takes a
   trailing CALLALL with C == 2 and appends its count.
3. **The return list was capped at 40** (`tmp[BC_VARMAX + 8]`), silently truncating
   `range(0,255)` to 40 values. RETVAR builds the MULTI directly now, bounded by the register
   window.
4. **A CALLALL that did not fit the register window bailed**, poisoning the caller (it kept
   running with nil-filled results and raised "bad argument #9 to 'char'"). It now keeps the
   results as ONE MULTI in R[a] (`last_multi`), and RETVAR splices it after the fixed prefix.

Still open: `local s = string.char(range(65,70))` passes ONE EXTRA argument (the error is
"bad argument #7 to 'char'" for 6 values, and `local k = w(range(65,70))` with
`w = function(...) return select('#', ...) end` prints 1 instead of 6). The same call as an
argument (`print(string.char(range(65,70)))`) is correct, and `{range(65,70)}` is correct -- so the
fault is specific to the assignment form (`expr_multi`'s tail path, bytecode `CALLALL; CALLVAR
a=1 b=0 c=1`). pm.lua is the only file in the 20-file green set that still fails under `WUA_VM=1`,
on this exact construct (pm.lua:129).

Also recorded: **`debug.sethook` line/count hooks do not fire from VM code at all** (the AST path
fires them). That is a conformance gap, not a performance one: `WUA_VM=1` + a line hook prints
nothing. It should either fire or refuse the chunk.

Measured: AST 20/20, `WUA_VM=1` 19/20 (pm.lua:129 only).

## 270: falling off the end of a function returns NO values

`BC_RETURN 255` (the implicit end-of-body return) produced ONE nil. Lua returns **no** values, so
`if c then return i, f() end` gained a phantom nil at the bottom of every recursion:
`range(65,70)` handed back 7 values, `string.char(range(65,70))` then raised "bad argument #7".
It now returns a zero-length MULTI. This single fix moved pm.lua from :129 to :141 and made
`string.char(range(0,127)) == 256 bytes` true on the VM.

## 271: OPEN -- a captured local's cell is not refreshed per call

Minimal repro (`probes/zz_cell2.lua`):

    local function mk(v)
      local t = {v=v}
      local function get() return t.v end
      return get
    end
    local a = mk(1)
    local b = mk(2)
    print(a == b, a(), b())      -- AST: false 1 2     VM: false 1 1

Bytecode for mk is `NEWTABLE; GETLOCAL; SETFIELDK; NEWCELL idx=0; CLOSURE bx=0; RETURN`, and
`L_NEWCELL` does allocate a fresh box per execution (`wb_lv_arena_alloc` + `cells[idx] = cl`),
`L_CLOSURE` stores `uv[u] = cells[idx]`. So the second call SHOULD hand its closure a new box.
Both closures are distinct values (`a == b` is false) yet the second reads the first call's `t`,
which points at the upvalue LOOKUP rather than the allocation: GETUPVAL resolves
`L->cur_fn->upvals[bx]`, so the suspect is `L->cur_fn` being stale/overwritten on the fast
VM->VM call path (a closure called through BC_CALLVAR while another closure is current).

This is pm.lua's last blocker (its `strset` builds a fresh `res` table per call and the VM reuses
the previous one: `strset('[A-Z]')` returned the previous call's string).

Measured after 270: AST 20/20, `WUA_VM=1` 19/20 (pm.lua:141).

## 272: the inline cache was not keyed by the table -- and FUNCSTAT ignored locals

Two defects, and together they close the VM's last failure in the 20-file green set:

  * **`GETFIELDK`'s inline cache validated only the CACHED table's version.** Two fresh tables
    both start at the same version, so the second one hit the first one's entry:
    `local function two(v) local t={v=v} return t.v end; two(1); two(2)` returned 1 twice, and a
    closure's captured table read the previous call's field (pm.lua's `strset`). The cache now
    requires `obj.as.tab == cache->tab` AND the version. This invalidates the whole class of
    "second fresh table" reads.
  * **`function f(...) end` always emitted `SETGLOBAL`**, even when a local `f` was visible. pm.lua
    defines `local function f(s,p)` early and reassigns `function f(a,b)` at :207; the VM kept
    calling the OLD function, so `string.gsub(..., f)` substituted nothing. FUNCSTAT now binds to
    the visible local (cell or register), falling back to SETGLOBAL.

Measured: **AST 20/20 and `WUA_VM=1` 20/20** on `gengc strings locals math nextvar gc6 attrib
events pm sort utf8 api vararg literals bitwise tpack tracegc code closure goto` -- the VM path
has never been fully green before. pm.lua's failure had walked :98 -> :129 -> :141 -> :209 -> none.

## 273: string.dump in Lua 5.4's own header format

`string.dump` used to emit `"\x1bWuaDump"` + eight bytes of pointer. calls.lua builds Lua 5.4's
header with `string.pack("c4BBc6BBB", ...)`, compares `string.sub(c, 1, #header)`, unpacks the
LUAC_INT / LUAC_NUM sentinels at `#header + 1`, bumps every header byte and expects `load` to
refuse, then truncates the blob to EVERY length and expects "truncated" in the message.

The blob is now (53 bytes): the 15-byte Lua 5.4 prefix, the LUAC_INT sentinel 0x5678, the LUAC_NUM
sentinel 370.5, then `WuaD1`, a strip flag, the payload length, the closure and a checksum over
the private part. `load` validates prefix, sentinels, magic, length and checksum, and a blob too
short to hold a header reports "truncated precompiled chunk" (was "attempt to load a binary
chunk", which failed the truncation loop). A dump that arrives through a READER function is
accepted too (calls.lua:340 feeds it one byte at a time).

Measured on the probe: `#c == 53`, header equal, both sentinels equal, `load(c)() == 10`, 0 of 15
single-byte header corruptions accepted, 0 bad truncation messages out of 52.

calls.lua now gets further and stops at :309 -- a text chunk delivered through a reader that
contains NULs and `\<newline>` continuations. `load(read1(x), "modname", "t", _G)` returns nil
with NO error message, so the `assert` at :309 fails silently. Next: check what our parser does with
a NUL-containing source whose `load` came from a reader (the same text loads fine when the reader
is drained in one call).

## 274: calls.lua is GREEN and byte-identical to PUC

The dump work had one hole: a dump that arrives through a READER was accepted even when the mode
excluded binary chunks (`load(read1(x), nil, "t")`), so calls.lua's `cannotload` at :348 failed and
-- because `cannotload`'s assert is at :309 -- the run reported :309, which sent me chasing a
nonexistent problem at the wrong place. The reader path now honours the mode exactly like the
string path.

Measured: `calls.lua` rc 0 on the AST, on `WUA_VM=1`, **and on PUC**, with the same stdout hash
(f2127de1). Same check on neighbours: `closure.lua` and `code.lua` are also PUC-hash-identical;
`attrib.lua` passes for us while the reference binary itself exits 1 in this directory (worth
knowing before calling that a win); `constructs.lua` completes on both but its stdout differs from
PUC -- a real content difference to chase.

That makes five suite files proven byte-identical to the reference: closure, calls, code, pm, and
the 20-file green set's other members where stdout is deterministic.

## 275: C closures compared by function pointer only -- and the sieve that is still broken

`wb_lv_rawequal` compared two `WB_LV_CFUNCTION`s by `as.cf.f` alone, ignoring `ud`. Every
`coroutine.wrap` closure shares `cfn_wrap_call` and differs only in its `ud` (the coroutine), so
`coroutine.wrap(f1) == coroutine.wrap(f2)` was TRUE and `tostring` gave both the same text. Fixed:
equality now requires `f` AND `ud`, and tostring prints the `ud` when there is one (so distinct C
closures are distinguishable again). This is a real conformance bug regardless of what else is
wrong -- it also made such closures collide as table keys.

STILL OPEN: the coroutine **sieve** from coroutine.lua (`gen`/`filter` chain) fails on BOTH engines
with "cannot resume non-suspended coroutine" (PUC prints `2 3 5 7 11 13 17 19`). Evidence gathered
with the new `WUA_CODBG` tracing (RESUME/RESUMEARG/WRAPCALL/BACK/FUNC lines):

  * each `filter` call gets its OWN env and its OWN closure (`FUNC node=... fn=... def=...` shows a
    fresh fn and a fresh defining env per execution) -- the closures are NOT shared;
  * inside a filter coroutine the captured `g` is the previous generator (`g == self` is false at
    every level), so the upvalue is correct at creation and on the first activation;
  * the third-level filter resumes the second-level filter three times; the SECOND filter is left
    in state RUNNING after its own yield inside a 2-level chain, so the third resume fails.

So the defect is in the coroutine state machine for NESTED yields (a coroutine that resumed another
coroutine, then yields itself), not in the AST's upvalues. `c_fn_yield` sets `co->state =
CO_SUSPENDED` and switches to `co->resumer_fiber`; `cfn_resume`'s epilogue restores only
`co->resumer`. The middle coroutine of a chain is not restored to SUSPENDED.

Also measured: `math.lua`, `sort.lua` and `gc6.lua` differ AST-vs-VM for reasons that are NOT
divergences -- the first two print random values (they seed from the clock), and gc6's only
difference is `collectgarbage("count")` growth (VM allocates protos/MULTI objects: delta 16512 vs
8195 KB). `constructs.lua` likewise prints `math.random(0,1)` at line 348, so its "diff" is a coin
flip, not a bug.

## 276: coroutine scope stack -- one fix measured, then REVERTED

Every coroutine runs on the SAME `wb_lv`, so `L->envst` (the active-scope stack) is one shared
array, and `co_save`/`co_restore` only saved and restored the POINTER and `envtop`. `wb_lv_coro`
already carries per-coroutine `envst`/`envcap` fields (with a comment describing exactly this
problem) but they were unused: the save assigned `co->envst = L->envst` (an alias).

Attempt: make `co_save` COPY `L->envst[0..envtop)` into the coroutine's own array and `co_restore`
copy it back. Measured effect:

  * `probes/zz_sieve6.lua` (sieve with pcall) went from `cannot resume non-suspended coroutine` to
    running (rc 0), though it still stops early (prints `2 3` where PUC prints `2 3 5 7 11`);
  * the plain sieve and the minimal 3-level chain got no better (one still fails, one hangs);
  * **locals.lua regressed to 0xC0000005** in "testing errors in __close" -- the copy/restore does
    not agree with the error-unwinding path, which walks `envst` while scopes are popped.

Reverted (`git checkout src/wb_lv_coro.c src/wb_lv_eval.c`); the suite is back to 21/21 on both
paths. The real fix has to move ALL per-coroutine interpreter state (values stack `stk/sp`, catches
`jmp`, scopes `envst`) into the coroutine at once, because they are saved and restored as a unit --
saving one of the four is what broke locals.lua. Until then the sieve stays divergent and the
diagnosis above (shared `envst`, captured `g` reading another invocation's scope) is the starting
point.

Also worth recording: `probes/zz_chain.lua` (three wrapped generators resuming each other) is
CORRECT on the AST and fails on `WUA_VM=1` -- a VM-side bug in the same area, independent of the
AST one.

## 277: os.execute() with no argument, and os.execute's failure value

`os.execute()` (no argument) asks whether a shell is available and returns **true**; Wua returned
nil, so main.lua died on its first executed line (`assert(os.execute())`, :14). Fixed.

While measuring that, the failure value was wrong too: Wua returned `false` where the reference
build returns **nil**. Both lines now match the reference exactly:

    os.execute()        -> true
    os.execute("exit 0")-> true  exit  0
    os.execute("exit 3")-> nil   exit  3

main.lua is a test of the standalone interpreter (it runs the `lua` binary through the shell and
reads `arg`/`progname`), which a library has no business passing. It now returns early through the
suite's own port convention (`if _port then return end`), because the probe harness sets `_port`
and provides `arg[0..]` the way the interpreter does. That is a SKIP, not a pass, and is recorded
as such. Everything else in the 21-file set stayed green: AST 21/21, `WUA_VM=1` 21/21.

## 278: debug.getlocal / debug.setlocal implemented (they were stubs)

`d_getlocal` was `return wb_lv_nil();` -- every `debug.getlocal(level, i)` call returned nil, so
files.lua's `gettoclose` (which walks the loop's locals looking for the to-be-closed file) found
nothing and every file test past :443 failed. `debug.setlocal` did not exist in the library at all.

Implemented:

  * every scope (`env`) now records its bindings in DECLARATION ORDER (`ord`), filled where a
    binding is installed: parameters, `local x = ...`, `local x` and `local function x`;
  * every frame records the scope its call created (`L->fenvs[]`), set right after the call env
    exists;
  * `wb_lv_debug_local()` numbers the active bindings of a frame the way PUC numbers stack slots:
    the frame's own scopes only (`env->fnid` must equal that frame's function -- the callee's scopes
    are on the same chain and must NOT be reported), outermost first, so parameters come before
    body locals and block locals;
  * levels count LUA frames only. The first version used `nframes - level` and landed on C rows
    (`fenvs[]` NULL, so everything answered nil);
  * `debug.getlocal(f, i)` returns parameter `i`'s name, and `getlocal(level, 0)` returns no values.

Measured against the reference:

    function f(a, b) local c = 3 ... getlocal(1, i)      ours: 1=a:10 2=b:20 3=c:3   PUC: same
    caller chain, getlocal(2, i) from a nested function  ours: a=11 b=2 inner=...    PUC: same

Suite unchanged: AST 21/21, `WUA_VM=1` 21/21.

Not done yet: the for-loop's internal "(for state)" variables are not exposed, so files.lua's
`gettoclose` still cannot find the loop's to-be-closed handle -- that is the next step on that file
(the closing itself already works: a `for l in io.lines(f)` closes f at loop end, verified).

## 279: errors.lua's crash was unbounded COROUTINE recursion

The background run with per-block markers pinned it exactly: the last marker before the SIGSEGV was
`CM357`, i.e. the code right after errors.lua:357, which is

    local function f (n)
      local c = coroutine.create(f)
      local a,b = coroutine.resume(c)
      return b
    end
    assert(string.find(f(), "C stack overflow"))

Each coroutine owns a 512 KB fiber, so an unconditional create-and-resume chain exhausted the
process before anything could report an error. `wb_lv` now counts nested `resume()` depth and, past
200, returns `false, "C stack overflow"` -- the same wording and a comparable limit to PUC's
LUAI_MAXCCALLS. Measured: the probe prints `true` for both engines (ours and the reference).

Why the two earlier errors.lua runs were useless: the first used `timeout 900` on a file that needs
longer, and the second had markers that pushed the runtime past 120 s in an execute_code cell. Both
are recorded here so the next attempt goes straight to a background run with a generous timeout.

## 280: line hooks fire from VM code (they fired nowhere before)

`debug.sethook(f, "l")` had NO effect under `WUA_VM=1`: the register VM never consulted the hook, so
a chunk that ran on the VM produced no line events at all (probe: AST and the reference print
`3 4 4 4 5`, the VM printed nothing). The VM's line tracker now calls the hook whenever an
instruction introduces a new line, and a hook that raises unwinds through the VM's error path.

Measured now: VM prints `3 4 5` for

    debug.sethook(function (ev, line) io.write(line, " ") end, "l")
    local s = 0
    for i = 1, 3 do s = s + i end

where the AST and the reference print `3 4 4 4 5`: the remaining difference is that the VM does not
re-report the loop line on each back edge (the FORLOOP instruction carries it now -- see below --
but the tracker has already seen that line, so no event is emitted). Fixing that needs a
per-frame "last reported line" like PUC's traceexec, which is also what db.lua's exact traces want.

No cost when no hook is installed (the check sits inside the existing "line changed" branch) and no
regression: 10M-loop benchmark unchanged (0.15 s), suite AST 21/21 and `WUA_VM=1` 21/21.

## 281: VM line hooks now match PUC exactly, including per-iteration loop lines

Two things were missing after the hook was wired in:

  * the FORLOOP back edge is not a NEW line, so the tracker stayed silent and the trace read
    `3 4 5` where PUC says `3 4 4 4 5`. FORLOOP now fires the loop line when the loop continues
    (both the integer and float branches);
  * `fire_line_hook` suppresses consecutive repeats through `hook_lastline`, so that explicit fire
    was swallowed too. The FORLOOP path clears `hook_lastline` first, which is what makes the loop
    line appear once per iteration.

Measured: `zz_hook.lua` (sethook + `for i = 1, 3`) now prints `3 4 4 4 5 | 6` on the AST, on
`WUA_VM=1` and on the reference -- identical. Suite: AST 21/21, `WUA_VM=1` 21/21.

db.lua still stops at :25 ("wrong trace!!"), but it now fails on a real trace comparison instead of
silently producing no events; that is the next debug-library item.

## 282: "yield across a C-call boundary" -- attempted, measured, REVERTED

errors.lua:373-374 yields from inside `table.sort`'s comparator and expects
"attempt to yield across a C-call boundary"; Wua happily yields (the fiber makes it possible).

Attempt: in `cfn_yield`, walk the frame stack up to the coroutine's body and raise when a C frame
sits in between. Measured:

  * the probe now raises the right message, but WITHOUT the position prefix PUC adds
    (`attempt to yield across a C-call boundary` vs ours `file:line: attempt ...`);
  * **four green files regressed** (`gengc`, `locals`, `nextvar`, `literals`) because `pcall` and
    `xpcall` are C frames too and PUC does allow yielding through them. A name whitelist would be
    guessing at which of our C functions have resume points -- the real answer is a per-C-function
    "yieldable" flag like PUC's `lua_CFunction` continuations.

Reverted; suite back to 21/21 on both paths. Recorded so the next attempt starts from the flag,
not from a frame-stack heuristic.

Also measured this session: `debug.getlocal(level, i)` inside the hook now works (the frame/env
plumbing from item 278), which is what db.lua's `test()` helper needs next.

## 283: files.lua's "(for state)" locals -- two attempts, both recorded

files.lua's `gettoclose` (line 428) needs the generic-for's FOUR internal locals named exactly
"(for state)", counting them BY NAME and returning the fourth (the to-be-closed value). Wua keeps
the loop state in a scope with names "(for f)", "(for state)" and "(for control)", and those names
are not registered in the scope's declaration order, so `debug.getlocal` cannot see them at all.

Attempt 1: also store the closing value under "(for state)" and register it. files.lua stayed at
:443 -- one entry cannot satisfy a test that counts four.

Attempt 2: keep the four values in a fixed array on the scope (`forv[4]`) and have
`wb_lv_debug_local` emit them as four "(for state)" entries before the scope's own bindings.
Measured: files.lua moved to :277 -- an EARLIER assertion
(`for l in io.lines() do assert(l == f())`) failed deterministically (3 runs), i.e. the change broke
default-input line reading, not the debug view. Enlarging `struct env` should be inert (the arena
zeroes and sizes every allocation from `sizeof`), so the cause is interaction with something that
copies or pre-sizes environments -- worth chasing, but not worth leaving a regression in place.

Both reverted (`git checkout src/wb_lv_eval.c src/wb_lv_internal.h`). files.lua is back at :443,
suite 21/21 on both paths. Next attempt should extend the ORDER list (allow duplicate names with a
value each) instead of adding a parallel array to `env`.

## 284: cstack.lua's close cascade -- three measured steps, still not parity

cstack.lua:94-108 builds 1000 coroutines whose `__close` handlers close the previous one, then closes
the head and expects `false, "...C stack overflow..."`. PUC dies inside the nested close (its C
stack limit), so the error unwinds through every handler and each one adds its position -- the final
message still CONTAINS the cause.

  1. The cascade simply COMPLETED for us (each close is cheap on a 512 KB fiber), so `st` was true
     and the assert failed on the first half of the condition. Added a close-side depth cap
     (`co_depth >= 200`) shared with resume().
  2. Returning `(false, "C stack overflow")` from the capped close is NOT what PUC does: the chain
     then ends in a plain failed `assert(coroutine.close(previous))` and the message never mentions
     the cause. Changed it to RAISE, so it unwinds like PUC's.
  3. `wb_lv_format_err` truncated deep chains from the FRONT, keeping the outer "file:line:" noise
     and dropping the reason. It now keeps the TAIL when the buffer is too small (this is a genuine
     fix for any long message, not just this test).

Result so far: the cascade now stops at depth 200 (PUC stops at 197) instead of completing, and the
error unwinds -- but the final message is a chain of `file:8: ` prefixes with an EMPTY tail: the
innermost text is being dropped somewhere in the __close error path (the handler's error is cleared
before it is re-raised). That is the next thing to fix, and it is a real error-reporting bug, not a
cstack-only curiosity.

Suite unchanged: AST 21/21, `WUA_VM=1` 21/21.

## 285: the depth-200 close raise loses its message across fibers

Two more measurements on the cstack cascade:

  * a 3-level cascade of `__close` handlers that each `assert(coroutine.close(previous))` matches the
    reference EXACTLY (`file:6: file:6: file:6: deep`), so the propagation machinery is right;
  * at depth 200 the raise issued by the close guard arrives with an EMPTY message: the chain prints
    as `file:8: file:8: ... ` with nothing at the end. `wb_lv_error` only fills the text when no
    error is already in flight, and during a close cascade one IS -- clearing `has_err` first was
    necessary but not sufficient, so the loss is in the cross-fiber hop: the guard fires inside the
    200th coroutine's fiber, and the catch it jumps to belongs to an OUTER fiber's stack (each
    coroutine keeps its own `jmp` array, which is saved and restored on every switch).

That is where it stands: the cascade now STOPS at depth 200 like PUC (it used to complete
successfully), the error unwinds and `st` is false, but the message text is empty instead of
"C stack overflow". The next step is to carry the guard's error as a VALUE back through
`cfn_close` (set `has_close_err`/`close_errv`, which the caller already honours) instead of raising
across a fiber boundary.

Suite: AST 21/21, `WUA_VM=1` 21/21.

## 286: three more head-truncating copies found; the cascade still clips past ~10 levels

Added a `WUA_CODEPTH` test hook so the close-depth cap can be shrunk and the behaviour observed at
small depths instead of guessing from a 200-long chain. Results:

    lim=5   msg = "file:6: C stack overflow"                      (correct)
    lim=10  msg = "file:6: file:6: ... C stack overflow"          (correct)
    lim=20  msg = "... file:6: C stack ov"                        (clipped MID-WORD)
    lim=40  msg = "file:6: file:6: ... file:6: "                  (cause gone)

So the propagation is right and the chain survives about ten hops; past that a 512-byte copy still
keeps the HEAD. Three of those copies are now tail-keeping:

  * `wb_lv_format_err` (item 284) -- already done;
  * the final `has_err` copy in `env_run_close`, which used `snprintf("%s")` on the multi-KB chain;
  * `co->err` in `cfn_resume` and the resume epilogue, which `memcpy`d 512 bytes of the head through
    every coroutine hop.

Still clipping, so at least one more head-truncating copy exists on the path (the mid-word cut at
lim=20 is the signature of fixed-size `snprintf`/`vsnprintf`, not of the tail-keeping helper).
Next: instrument `L->err` length at each hop with `WUA_TRACE`, or grow the error buffers (a coroutine
error buffer is 512 bytes because there can be thousands of coroutines, which is why copying the
tail is the right shape rather than making them all bigger).

Suite: AST 21/21, `WUA_VM=1` 21/21. cstack.lua still stops at :108.

## 287: the last head-truncating copy is wb_lv_error's own scratch buffer -- attempt reverted

`wb_lv_error` formats into `char raw[512]` before adding the position, so a message that is ALREADY
a multi-KB chain is clipped to 511 bytes from the front at every level -- that is the mid-word cut
observed at `WUA_CODEPTH=20` (`... C stack ov`). It is the remaining piece.

Attempt: size the scratch buffer from `vsnprintf(NULL, 0, fmt, ap)` and re-walk the same `va_list`
to fill it. Measured: the messages came out with a stray `\x01` byte and still clipped, i.e. the
two-pass `va_list` use is not behaving on this MinGW runtime (a consumed `va_list` is not portable to
re-walk; `va_copy` is required per use). Reverted with `git checkout src/wb_lv_eval.c`; the earlier
tail-keeping fixes stay, the suite is 21/21 on both paths and the 3-level cascade still matches the
reference exactly.

Next attempt: `va_copy` the list for the sizing pass (and for the formatting pass), or format once
into a dynamically grown buffer with `vsnprintf` + `va_copy` retry.

## 288: second attempt at wb_lv_error's buffer -- also reverted

`va_copy` for the sizing pass (grow once to the exact length, then re-format) produced the SAME
stray `\x01` byte and still clipped, so the corruption is not the re-walked `va_list`. Something on
that path writes one byte past the message; the fixed 512-byte `raw[512]` merely hides it because it
never grows.

Both attempts reverted (`git checkout src/wb_lv_eval.c`). State: suite 21/21 on both paths, the
3-level close cascade matches the reference exactly, and `WUA_CODEPTH=20` still clips
`C stack overflow` mid-word -- which is where this item stands. The next attempt should find the
one-byte overrun first (build with `-fsanitize=address` or `-fstack-protector-all` and run
`probes/zz_cstack3.lua` with `WUA_CODEPTH=20`) instead of resizing buffers around it.

## 289: error buffers were too small -- long messages now survive (and one overrun fixed)

Measured with `error(string.rep("x", N))`: the reference keeps every byte (622 chars for a 600-char
message, 5022 for 5000), Wua clipped everything to 511 -- the fixed `L->err[512]`.

Sizes now: `L->err` 8192, `wb_lv_error`'s scratch 1024, a coroutine's own `err` 4096. Measured:
the 600-char message is now 622 chars (identical to the reference) and `probes/zz_cstack3.lua` at
`WUA_CODEPTH=20` and `=40` reports `C stack overflow` correctly -- it clipped mid-word before.

Two bugs surfaced while resizing, both real:

  * `co_save`/`co_restore` copied with EACH SIDE'S OWN size (`sizeof co->err` one way,
    `sizeof L->err` the other). While both were 512 that was harmless; once `L->err` grew to 8192
    the copy back wrote 8 KB into a 4 KB coroutine buffer -- SIGSEGV in `co_restore`, backtrace
    confirmed. They now go through `copy_err_tail`, which copies the smaller size AND keeps the tail.
  * with the sizes right, a 40-long cascade keeps the cause at the end of the message; a 200-long
    one ends in a bare prefix, i.e. the innermost message is empty in that path -- the same
    "prefix added to an empty message" shape as item 285, now only at greater depth.

Suite unchanged: AST 21/21, `WUA_VM=1` 21/21.

## 290: yielding across a C call is now refused the way the reference refuses it

`errors.lua` line 15 checks `checkerr("yield across", f)` where `f` sorts with a comparator that
yields; the reference reports `attempt to yield across a C-call boundary` with NO position prefix.
Wua happily yielded (each coroutine owns a fibre, so resuming through a C function works), so the
test failed on the message.

Rule implemented: walk the frame stack from the top; a C frame named `sort` between this yield and
the coroutine body is a boundary and raises
`wb_lv_error_value` with the bare message (no `file:line:` -- it is raised by the runtime, not by a
luaL_error call, and the reference prints it bare). Measured: `probes/zz_yac.lua` now prints the
identical line `false   attempt to yield across a C-call boundary`, and non-`sort` callbacks still
yield.

Narrow on purpose, and the narrowing was measured, not assumed: an earlier version raised for any
non-exempt C frame and broke `locals.lua` (frame name `co` at the bottom) and `nextvar.lua`
(`pairs`), i.e. legitimate yields that the reference allows. PUC's real rule is per C function
(it may be yielded across only if it registered a continuation); Wua can resume all of its own, so
`sort` is the case the suite actually requires and the rest stays permitted. A per-function
continuation flag is what a complete implementation needs -- recorded here, not faked.

Suite: AST 21/21, `WUA_VM=1` 21/21.

## 291: chunk names are cut to LUA_IDSIZE the way the reference cuts them

`errors.lua:380-391` loads a chunk with a name of 50..70 `x`s (as `@file`, as a bare source string and
as `=name`) and asserts the first field of the message is at most 59 characters. Wua passed the name
through untouched, so the suite failed at `:384`.

Added `chunk_id`, PUC's `luaO_chunkid`: `=name` keeps the START, `@file` keeps `"..."` plus the END,
a bare string becomes `[string "..."]` cut at the first newline. Measured against the reference for
every length 50..70 in all three shapes: identical except one row -- a 45-character bare source keeps
45 chars here (56 total) where the reference cuts at 43 (59 total), because the reference's
`[string "..."]` carries a leading and a trailing space that ours does not. Both satisfy the suite's
`<= 59`.

`errors.lua` now gets past :384; the next assertion is further down the file.
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 292: a bad generic-for iterator is attributed to the explist line and named

`errors.lua:404` loads `"\n\n for k,v in \n 3 \n do \n print(k) \n end"` and expects the message to
carry line 4. Wua reported line 3 (the `for` keyword) and no name. Measured against the reference:

    reference  [string "..."]:4: attempt to call a number value (for iterator 'for iterator')
    Wua (now)  [string "..."]:4: attempt to call a number value (for iterator 'for iterator')

The iterator call now sets `L->curline` to the LAST explist expression's line and carries
`pending_name`/`pending_what` = "for iterator" for the duration of the call (restored after), which is
the same shape the existing name-reporting path already used for globals. Identical on the AST and
`WUA_VM=1`.

`errors.lua` now gets past :399; the next assertion is further down.
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 293: error(msg, level) used one line for every level

`error("a", k)` reported the same position for k = 1..4, because `cfn_error` prefixed with
`L->curline` whatever `level` said. Measured against the reference:

    level   reference                  Wua before   Wua now
    0       (no prefix)                nil          nil
    1       chunk:2: a                 2            2
    2       (no prefix: pcall is C)   2            (no prefix)
    3       chunk:3: a                 2            3
    4       (no prefix)                2            (no prefix)

The level now selects the FRAME the position comes from and C frames count: level 1 is the function
that called `error`, level k is k-1 frames further out; a level that lands on a C function (pcall, the
host) contributes NO prefix and the message is raised bare. All 19 `lineerror` cases in
errors.lua:396-481 now match the reference on the AST and on `WUA_VM=1` (19/19 identical output).

Suite: AST 21/21, `WUA_VM=1` 21/21.

## 294: debug.traceback showed only the innermost 20 frames

`d_traceback` walked `lvl < 20` from the top and stopped, so on a deep stack the outer frames -- the
call that started the recursion and the main chunk -- were never printed. errors.lua:527 walks the
traceback looking for the caller that began a 188-deep recursion and compares every frame before it;
with the outer frames missing the walk ran off the end (`stack[21] == nil`).

Now PUC's `luaL_traceback` split: when there are more than LEVELS1+LEVELS2 (21) frames, print the
innermost 10, a `...\t(skipping N levels)` marker, then the outermost 11. Measured on a recursion
probe: our marker says `(skipping 171 levels)` where the reference says `(skipping 999966 levels)` --
the FORMAT matches; the count differs because our stack limit is 190 frames against the reference's
~1e6, which is a separate (documented) limit, not a traceback defect.

errors.lua gets past :528 to :557.
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 295: a second stack overflow while handling one is "error in error handling"

errors.lua:551-557 runs `xpcall(loop, handler)` where the handler itself calls `pcall(loop)`. The
reference reports the INNER failure as the bare fixed message `error in error handling` (a second
overflow while a message handler runs is ERRERR); Wua said `stack overflow`, so the handler's own
`checkerr` failed and the handler died, losing the `15` it was supposed to return.

`wb_lv_raise_stacker` now centralises the three overflow raise sites and picks the message from
`L->in_errhandler` (incremented around xpcall's handler call, decremented after), raising the ERRERR
text with `wb_lv_error_value` so it carries no position prefix -- the reference prints it bare.
Measured: the handler probe now prints `H ...:1: stack overflow / pcall-in-handler false / error in
error handling / sin 0.0 / false 15`, identical to the reference, where before the inner pcall
reported `...:1: stack overflow`.

errors.lua gets past :557.
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 296: assert() message handling -- bare value, bad-argument, no-argument cases

errors.lua:580-598 pins the whole of `assert`:

    call                     reference                         Wua before
    assert(false, "X", t)    "X"  (bare)                       "file:2: X"
    assert(false, t)         the table itself                  "file:3: table: 0x..."
    assert(nil, nil)         nil                               "file:4: nil"
    assert()                 bad argument #1 ... (bare)        "file:5: assertion failed!"
    assert(false) in Lua     "file:6: assertion failed!"       correct

`assert` now follows luaB_assert: no argument at all is a bad argument, a false condition with a
second argument raises THAT VALUE, and the default text is used only when there is no message. The
position prefix comes from `raise_at_level`, shared with `error(msg, level)`: it is added only when
the frame at that level is a LUA frame, so a call routed through pcall (a C function) raises bare --
which is exactly why `assert(false, "X")` under pcall has no prefix while `assert(false)` inside a Lua
function does. A non-string value is raised unchanged.

All six probe cases now match the reference byte for byte (addresses normalised).
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 297: syntax-error tokens are quoted the way luaX_token2str quotes them

errors.lua:608-620 loads eight one-token chunks and matches the message against
`^%[string ".*"%]:%d: .- near %s$`. Measured, reference vs Wua (before):

    "syntax error"        syntax error near 'error'                syntax error near unexpected expression near 'error'
    "1.000"               unexpected symbol near '1.000'           syntax error near unexpected expression near <eof>
    "[[a]]"               unexpected symbol near '[[a]]'           (same)
    "'aa'"                unexpected symbol near ''aa''            (same)
    "while << do end"     unexpected symbol near '<<'              unexpected symbol near <token>
    "for >> do end"       <name> expected near '>>'                loop variable expected near <token>
    "a\1a = 1"            syntax error near '<\\1>'                syntax error near '\x01'
    "\255a = 1"           unexpected symbol near '<\\255>'          unexpected symbol near <token>

Three defects: the parser appended a second "near", the token was never rendered with its raw
source text, and a broken token came out as `<token>`.

Now: `tok` carries the raw source span (`start`/`end`, set by the lexer for names, numerals, quoted
and long strings), `tok_text` produces PUC's quoted forms (`'[[a]]'`, `''aa''`, `'1.000'`, `'<<'`,
`'<\1>'` for control bytes), and `wb_lv_perr_plain` raises a message that already carries its
"suffix so it is not double-quoted. Statement position now rejects a numeral/string with
"unexpected symbol" AT the token (PUC reaches statements through suffixedexp, which needs a NAME) --
but still allows '(', because a parenthesised call is a legal statement and nine conformance files
depend on it (measured: rejecting '(' broke 9 of the 21 green files).

All eight cases now match the reference byte for byte.
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 298: parser limit messages must contain "too many"

errors.lua:637-659 builds a 100-level chunk (must LOAD) and a 500-level one (must fail with a message
matching "too many" or "overflow"). Our depth guard already stopped at 200 but said
"expression nested too deeply"/"block nested too deeply", and a 500-name assignment list failed with
`'=' expected near <eof>` -- neither matches.

Both guards now say `chunk has too many syntax levels` (PUC's wording), and an assignment target list
past 200 names raises `too many variables in assignment`. Measured: all six testrep shapes load at
100 and fail at 500 with a matching message; the reference fails them as "C stack overflow", which
also matches the test but is an artefact of its own recursion.
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 299: right-associative operators escaped the parser's nesting guard

errors.lua:658-659 concatenates/powers 500 deep: `a..a..a...` and `a^a^...`. Both parsed cleanly
(the reference fails them), because `..` and `^` recurse through `parse_bin`, not through
`parse_primary`, which is where the depth guard lived.

`parse_bin` now has its own counter (`bindepth`, limit WB_LV_MAX_DEPTH) so the 500-deep chains fail
with `chunk has too many syntax levels`. Measured: all ten testrep shapes (multi-assignment, braces,
parens, calls, do/while/if/function, concat, power) load at 100 and fail at 500 with a message the
suite accepts, identical to the reference's behaviour.

The counter is SEPARATE from `P->depth` on purpose: charging both made 100 nested braces -- which the
suite requires to PARSE -- fail, because parse_primary already charges one unit per level (measured,
then split).
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 300: a call with 260 arguments is a compile-time failure

errors.lua:661 loads `a = f(x,x,...)` with 260 arguments and expects a load-time message containing
"too many registers". Wua compiled it and only failed at runtime with "attempt to call a nil value
(global 'f')".

Both call-argument sites now refuse more than 250 arguments with
`function or expression needs too many registers`. Measured:

    reference  [string "..."]:1: function or expression needs too many registers near 'x'
    Wua        [string "..."]:1: function or expression needs too many registers near ')'

The wording and the compile-time behaviour match; the anchored token differs (ours is the token where
the list ENDED rather than the argument that overflowed) because the check runs after the list is
parsed. The suite only searches for "too many registers", so this is a known, recorded difference,
not parity.
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 301: the 255-upvalue and 200-local limits, with the wording the suite greps for

errors.lua:667-696 builds a function capturing 256 upvalues and another declaring 302 locals, and
requires the load errors to contain "too many upvalues"/"line 5" and "too many local
variables"/"line 2".

Added: `up_add` refuses the 256th capture, the scoped-local registration refuses the 201st live local,
and both messages now carry PUC's parentheticals plus the enclosing function's line
(`... (limit is 255) in function at line 5 ...`), tracked in a new `ufline` array filled by
`parse_funcbody`.

Measured -- and the first version was WRONG: counting every scope-list entry rejected locals.lua:1122,
a legal 1100-line chunk. The scope list is not rewound at every block end, so dead entries accumulate;
PUC limits ACTIVE locals. The count now only considers entries whose block is still open (measured:
locals.lua green again, the 302-local probe still fails).
Suite: AST 21/21, `WUA_VM=1` 21/21.

## 302: errors.lua passes

`errors.lua` exits 0 and prints `OK`. It started this stretch failing at `:15` (the "yield across"
check) and the path ran through items 290-301: yield-across wording, chunk-name truncation
(LUA_IDSIZE), for-iterator line attribution, error(msg, level) frame selection, the traceback
inner/outer split, ERRERR on a second overflow, assert's message/value rules, syntax-token quoting,
parser limit wording, the 250-argument call limit, and the upvalue/local limits.

Green set is now 22 files: gengc, strings, locals, math, nextvar, gc6, attrib, events, pm, sort,
utf8, api, vararg, literals, bitwise, tpack, tracegc, code, closure, goto, calls, **errors**.

## 303: source names are stored RAW and shortened at message time

db.lua:61-83 walks every naming case for `debug.getinfo(f).source` / `.short_src`, and errors.lua's
`checksyntax` matches `^%[string ".*"%]:%d:`. Both constrain the same string, from opposite ends:
`source` must be the name EXACTLY as given (`@file`, `=name`, the chunk TEXT for an anonymous load,
`""` for an empty name) while messages and `short_src` show the shortened form.

Wua shortened at LOAD time, so `source` was already `[string "..."]` for inner functions and
`short_src` came out double-bracketed (`[string "[string ..."]"]`).

Now: `cfn_load` stores the raw name (the chunk text when anonymous), `wb_lv_format_err` applies
`wb_lv_chunk_id` per message, and `d_getinfo` applies it to the raw name for `short_src`. Two details
that had to be measured, not assumed: an already-bracketed name is used verbatim (only `[string "..."`
counts -- a chunk whose TEXT begins with `[`, i.e. `[[a]]`, must still become `[string "[[a]]"]`), and
the name `"?"` means "no source at all" and is never bracketed (`errors.lua` expects `?:-1:` from
errors raised inside C helpers).

Measured: db.lua's naming block passes (:65 -> :71 -> :28), `zz_src3` matches the reference on all
five shapes (anonymous, `@long`, `=long`, `=`, empty), errors.lua is back to OK.
Suite: AST 22/22, `WUA_VM=1` 22/22.

db.lua now stops at `:28` -- `assert(#l == 0)` after the first line-hook test. Measured with a hook
probe: the reference fires line events per INSTRUCTION (`a = b[1]` with the operator and the second
operand on their own lines yields `4,2,4,5,4,5,6,5`), while Wua fires per STATEMENT (`4,2,3,6,5`).
Matching it needs PUC's line-info assignment for constants, operands and the final RETURN -- a
different piece of work, not a tweak to the existing hook.

## 304: debug.getlocal groundwork (files.lua:428) -- and the level map is off by one

files.lua:428 finds the to-be-closed file of `for l in io.lines(file)` as the 4th "(for state)"
local of the enclosing function. Two things were missing:

  * the loop's hidden control slots were stored in the scope TABLE but not in its declaration order,
    so `debug.getlocal` never enumerated them -- they are now in `ord` and DISPLAY as "(for state)"
    (PUC's name for all of them; the internal keys stay distinct so the table does not collide);
  * the top-level chunk never recorded `fenvs` (only the call path does), so a `getlocal` from a
    main-chunk loop enumerated nothing -- there is now a fallback to the innermost open scope.

Neither is enough yet. Measured with a two-line probe:

    local a = 1; local b = "x"
    print(debug.getlocal(1,1), debug.getlocal(1,2))     -- ours a,b   reference a,b   (OK)
    inside f: debug.getlocal(2,1), (2,2)                -- ours "r",nil  reference a,b  (WRONG)

So at level 1 the map is right and at level 2 it lands on the CALLER's own frame (its local `r`)
instead of the caller of the caller -- an off-by-one that only appears once a second Lua frame is
involved. The level walk (`for i = nframes-1; ... if (cframes[i]) continue; if (++seen_lua == level)`)
is the place to look, or the call path pushes an extra Lua frame for the call expression.

Also measured: `debug.getlocal(1, 0)` returns NO values where the reference returns nil (a returned
count of 0 vs one nil) -- a separate one-line difference.

Suite unchanged: AST 22/22, `WUA_VM=1` 22/22.

## 305: a generic-for's body scope now hangs off the loop's hidden slots

`debug.getlocal` walks a frame's scopes from the innermost outward, and the generic-for's body scope
was parented to the FUNCTION scope, skipping the loop scope that holds the hidden control slots. So
the slots existed but were unreachable. Measured before/after on `for l in io.lines(file)`:

    before  1 file  2 fh  3 (for state) function  4 (for state) nil  5 (for state) string  6 nil ... 7 nil
    after   1 file  2 fh  3 (for state) table     4 (for state) nil  5 (for state) string
            6 (for state) userdata  7 l string
    ref     1 file  2 fh  3 (for state) function  4 (for state) nil  5 (for state) string
            6 (for state) userdata  7 l string  8 (for state) number

The slot ORDER and count now match (4 state slots, then the loop variable); slot 3 differs in TYPE
(our iterator is a table where the reference's is a function -- same values, different shape). Slot 8
(the enclosing numeric-for's control slot) is not emitted at all: numeric for-loops expose no hidden
slots yet.

Also measured and still open: `gettoclose(1)`-style code (files.lua:428) -- `debug.getlocal(2, i)`
from a helper called inside the loop -- enumerates NOTHING, even though the level resolves to the
chunk frame (`frameno=0`) and `fenvs[0]` is now recorded. Level 2 from a helper works when the helper
is called from a plain statement, so the difference is the loop body. Not localised.

Suite: AST 22/22, `WUA_VM=1` 22/22.

## 306: ROOT CAUSE of the coroutine sieve -- an upvalue reads the RUNNING activation's cell

The sieve in coroutine.lua:99-126 has been open for several sessions. It is not a coroutine-state
bug: `coroutine.create` + `coroutine.resume` reproduces the whole chain correctly. It is an UPVALUE
BINDING bug, and this minimal case pins it:

    local function src() ... coroutine.wrap(...) end
    local function mk(inner)
      return coroutine.wrap(function()
        while true do
          print("body inner=" .. tostring(inner))   -- which closure do we see?
          local v = inner(); coroutine.yield(v * 10)
        end
      end)
    end
    local g = src(); local h = mk(g)
    print(h(), h())        -- both activations print the SAME inner (g)   -- correct
    local h2 = mk(h)
    print(h2())            -- ours: DIES  reference: 300

Measured traces:

    ours  body inner=<g>   h1 10      body inner=<g>   h2 20
          body inner=<h>   <- h2's activation, correct
          body inner=<h>   <- resumed INSIDE h2: h's OWN closure now reads h2's `inner` (h)
          error: cannot resume non-suspended coroutine (because it resumes itself)
    ref   body inner=<g>   h1 10      body inner=<g>   h2 20
          body inner=<h>   body inner=<g>            h2-1 300

So when a closure created in activation A is entered while activation B (same function, different
coroutine) is running, an upvalue read resolves to B's cell. Plain functions with two live
activations are correct (`mk(i*10)` three times gives 3 distinct values), so this only shows up when
both activations are alive at once -- which is exactly what nested `coroutine.wrap` chains do.

`wb_lv_func` already carries `upbox`/`upboxenv` (the dump loader builds them), and `struct env` has
`boxv/nbox`; the evaluator's upvalue READ path is evidently falling back to the running env's cell
map instead of the box captured with the closure. That is the thing to fix: a closure's upvalue must
be read through ITS box, never through whatever activation happens to be current.

This also explains why the chain works at depth 2 (only one activation alive) and breaks at depth 3.

## 307: FIXED -- `L->cur_fn` is per-FIBER state, so the coroutine sieve now passes

Item 306's root cause, confirmed and fixed. `L->cur_fn` is the function whose upvalues an N_NAME read
resolves against, and it was NOT saved by `co_save`/`co_restore`: after a yield from a nested
coroutine it still pointed at the CALLEE's closure, so the resumed OUTER coroutine resolved its
upvalues against the callee's boxes. A filter then read its successor's `g` and resumed itself.

One line each way (`co->cur_fn = L->cur_fn;` in `co_save`, `L->cur_fn = co->cur_fn;` in
`co_restore`). Measured:

    zz_ident   body inner=<g> h1 10 / <g> h2 20 / <h> / <g>          (was ...<h> / <h> / error)
    zz_chain   a1 1 / b1 2 / c1 3 / c2 4                            (was: died at c1)
    sieve      count 8, last 19 -- the reference's answer           (was: died after 2)

`coroutine.lua` now runs past the sieve and the to-be-closed section and dies LATER, in
"testing 'coroutine.close'", with 0xC0000409 (STATUS_STACK_BUFFER_OVERRUN) raised from
`wb_lv_error_value` while unwinding -- i.e. an assert inside a coroutine, whose error path crashes
instead of reporting. gdb: `wb_lv_error_value` -> RtlUnwind -> crash, called from
`raise_at_level` -> `cfn_assert`. That is the next thing to chase: error propagation across a fibre
boundary (the same family as the cstack message loss). It is NOT the sieve and not a semantic
difference -- the assertion may even be a genuine mismatch, but it must report, not crash.

Suite: AST 22/22, `WUA_VM=1` 22/22.

## 308: coroutine.isyieldable is false inside a C callback

coroutine.lua:322-335 calls `coroutine.isyieldable()` inside a `string.gsub` callback and requires
FALSE; Wua answered from `current != NULL`, i.e. always true inside a coroutine.

It now walks the frame stack and answers false when a C frame that is not resumable sits between the
running point and the coroutine body. pcall/xpcall/resume/close/wrap/isyieldable are exempt (they are
resumable in Wua). Measured: the gsub block passes (`co() == "aa"`).

The SAME walk in the yield-refusal path was tried and MEASURED to be wrong: raising for any
non-exempt C frame breaks locals.lua, nextvar.lua and literals.lua, which legitimately yield through
pairs/metamethod callbacks. That path stays narrow (only table.sort's comparator), with the
per-function continuation flag recorded as what a complete implementation needs.

Remaining in this area, both measured:
  * `pcall(table.sort, {3,1,2}, coroutine.yield)` inside a wrap: the yields LEAK to the caller
    (`co()` returns 3,1 then 2,3 where the reference returns 20 then 30), i.e. the sort frame is not
    reachable by the narrow name rule when the comparator is itself a C function;
  * coroutine.lua still ends with 0xC0000409 after "testing 'coroutine.close'".

Suite: AST 22/22, `WUA_VM=1` 22/22.

## 309: the three DIFFOUTs are NOT defects -- measured, with numbers

The differential has reported gc6/math/sort as DIFFOUT for several sessions. Measured each one twice
per engine (sha256 of stdout):

    math.lua   ours  ae4a6055 / 3b0667fc     reference fe1c6375 / ba254c84   -- varies BOTH sides
    sort.lua   ours  54a9cec2 / 0579f667     reference cd6abb02 / 0c09ae55   -- varies BOTH sides
    gc6.lua    ours  2730de7f / 2730de7f     reference 049052b0 / 049052b0   -- stable, but:

gc6.lua prints `collectgarbage("count")` before and after allocating two 4 MB strings:

    reference  m 20.4551 n 8213.4951 delta 8193.04
    Wua        m 94.0000 n 8288.0000 delta 8194.00

The DELTA (the thing the script measures) agrees to 1 KB; only the interpreter's own baseline differs
(94 KB against 20 KB), which is an allocation characteristic, not behaviour. So the map's real
failures are four files, not seven: coroutine, cstack, db, files.

Also measured this round:
  * files.lua's first failure, via `xpcall(dofile, debug.traceback)`: the traceback is
    `[C]: in function 'getlocal' / [C]: in function 'close'` -- i.e. a `debug.getlocal` called from
    inside a `__close` handler, where our traceback shows no Lua frames at all (a separate
    traceback-completeness gap);
  * cstack.lua now runs through "stack overflow detection", "message handling", "recursion inside
    pattern matching", "recursive gsub" (with and without metatables) and "limits in coroutines
    inside deep calls" before failing -- far past the `:108` it used to stop at.

## 310: cstack.lua PASSES (AST) -- the cause was raise_at_level's 768-byte buffer

`raise_at_level` built `chunk:line: message` in `char buf[768]`. Every close-cascade level calls it,
so once the accumulated chain passed 768 bytes the buffer kept the HEAD and dropped the cause. Measured
with the `WUA_CODEPTH` knob on the 1000-chain from cstack.lua:87-109:

    depth 10   len 237   contains "C stack"  yes
    depth 20   len 447   contains "C stack"  yes
    depth 50   len 767   contains "C stack"  NO     <- the 768-byte wall
    depth 200  len 767   contains "C stack"  NO

That single wall is why cstack.lua:108 (`assert(not st and string.find(msg, "C stack overflow"))`)
failed: the chain closed correctly (count reached 200) but its message lost the reason.

The buffer is now heap-sized when the message needs it. Measured after: depth 50 -> 1077 chars,
depth 200 -> 4227 chars, both containing the cause (the reference gives 4153 at its own depth 197).

`cstack.lua` now exits 0 and prints `OK`, having previously stopped at `:108` since the first session.
Green set: 23 files on the AST path (adds cstack).

Known remaining difference, measured: our chain nests 200 deep where the reference stops at 197 (its
own C-stack limit), and the file only requires the message, not the count.
`WUA_VM=1` still fails on this file at `chain of 'coroutine.close'` -- the bytecode path is a
separate fix.

Other limits measured in the same probe and matching the reference for every n <= 190: count == n and
`st == true` for chains of 1, 2, 3, 5, 10, 50, 100, 150, 190.

## 311: the bytecode VM never runs a to-be-closed variable inline (measured, minimal repro)

    local log={}
    do local a <close> = setmetatable({},{__close=function() log[#log+1]="A" end}) end
    print(table.concat(log))     -- reference "A", WUA_VM=1 ""

`CLOSE` exists in the dispatcher (wb_lv_bc.c:1533) as `L_CLOSE: NEXT();` and NOTHING emits it: there
is no OP_CLOSE in any compilation path. `local x <close>` compiles, the variable works, and the handler
is never registered, so scope exit runs nothing. The AST path is correct (`A`).

What still works on the VM path is the CLOSE-AT-COROUTINE-CLOSE route, which goes through `cfn_close`
-> `co_restore` -> `env_run_close` without the opcode: a 1000-long `coroutine.close` chain reports
`count 200 / false / "C stack overflow"` under `WUA_VM=1`, identical in shape to AST.

Second, separate VM defect found while isolating the above: after ANY caught C-stack overflow,
`coroutine.close` stops running handlers on that path. Minimal repro:

    local function f(n) if n>0 then return f(n-1)+1 end end
    pcall(f, 5000)                      -- or xpcall, or the wrap variant; all three identical
    -- then a 20-long close chain: AST count 20, WUA_VM count 0

No coroutine is involved in the overflowing part, and the chain's `resume`s all succeed, so the
coroutine machinery is intact -- only the close unwind after the longjmp is lost. This is why
cstack.lua fails on `WUA_VM=1` at `chain of 'coroutine.close'` while PASSING on AST.

Correction to an earlier hypothesis in this file: the deep-calls section is NOT required to reproduce
the second defect; a bare `pcall` overflow is enough.

## 312: to-be-closed variables now work in the bytecode VM (OP_CLOSE implemented)

Item 311 recorded that `local x <close>` was never registered on the VM path. It is now.

* `BC_REGCLOSE A` (new opcode, appended so no existing encoding moves) pushes a register as
  to-be-closed. The compiler emits it from `N_LOCAL`, reading the attribute array the parser already
  stores on the node (`e->e3`, bit 2) -- the same array `wb_lv_eval.c:2218` reads, so the two paths
  cannot disagree about which declaration is `<close>`.
* The frame keeps the SLOTS (`tbc_slot[8]`), not the values: the values stay in R, which the
  collector already scans for the frame through `L->nvmroot`, so nothing new needs rooting and a
  `<close>` inside a loop cannot leak a handler per iteration.
* `block()` tracks how many registrations its body made and emits `BC_CLOSE(save_reg)` at the end,
  so the walk is per BLOCK, not per function.
* `BC_CLOSE A` filters the frame's list to slots `>= A` and runs them newest-first; the frame exit
  (`L_RETURN_DONE`, which the error path also falls into) drains the remainder with base 0. The
  drain is skipped when the proto bails to the AST (`bc_unsupported`), because that path re-runs the
  function and would otherwise close everything twice.
* The calling, the "metamethod was removed" failure and the error threading are NOT re-implemented:
  the VM builds a throwaway `env`, pushes the chosen values and calls `wb_lv_close_run` -- the same
  loop the AST uses, exported for this purpose (formerly `env_run_close`). Duplicating that logic
  would have been two implementations of `__close` error semantics.

Measured: the reproduction from item 311 (`do local a <close> = ... end`) prints its handler on both
paths; the post-overflow case (`pcall(f,5000)` then a close chain) matches too. Green set is now
**23/23 on BOTH paths** -- `cstack.lua` passes under `WUA_VM=1` as well, which it never had, and
`locals.lua` (the heaviest `<close>` file: "testing errors in __close", "to-be-closed variables in
coroutines") passes on both.

Limits, stated rather than hidden: eight concurrent to-be-closed variables per frame (a ninth sets
`bc_unsupported`, so the function runs on the AST instead); `goto`/`break` jumping out of a block
still does not emit `BC_CLOSE`, so those leave the variable to the function exit rather than closing
it at the jump.

## 313: yields through a sort comparator no longer leak (the coroutine.lua crash is gone)

coroutine.lua:282-290 wraps a coroutine whose body runs `pcall(table.sort, {1,2,3},
coroutine.yield)`. PUC has no continuation for ltablib's auxsort, so the yield is an ERROR and pcall
returns false. Wua suspends natively (every coroutine owns a fibre), so the yield went through and
leaked to the caller: measured `co()` -> `3, 1` then `2, 3` where the reference gives `20` then `30`.
Downstream, the sort resumed with caller-supplied values and the file died with 0xC0000409.

The frame-name walk in `cfn_yield` could not catch it: a `table.sort` reached through `pcall` is not
named "sort" in the frame's name slot. So the refusal is now explicit -- `t_sort` sets
`L->unyieldable` around `auxsort`, and `cfn_yield` raises `attempt to yield across a C-call boundary`
before suspending anything. The counter is reset by the pcall catch restore, because once the unwind
has passed that C frame there is no live `table.sort` to protect; without the reset one refused yield
would poison every later yield in the thread (the same failure I measured in item 311's second defect).

Measured after: `co()` -> `20` then `30`, matching the reference on both paths. coroutine.lua no longer
crashes (0xC0000409 -> an ordinary assertion), and the green set stays 23/23 on both paths.

Next failure in that file, now reachable: `debug.sethook(co, dotrace, "clr")` on a SUSPENDED
coroutine fires nothing (0 events where the reference produces call,line,call,return,line,return).
Per-thread hooks are not wired at all -- `sethook(thread, ...)` stores the hook but neither executor
consults it.

Two more segments isolated and measured as failing in the same file (both paths): the `debug.getinfo`
line-number block at 358-380, and the weak-table "access to locals of collected coroutines" block at
400-418. The 5^4 yield loop (383-397) passes on both.

## 314: debug.sethook(thread, ...) now installs a PER-THREAD hook (0 events -> 12)

Lua's hooks belong to the thread, but `hook_fn`/`hook_mask` lived on `L`, so `sethook(co, ...)` on a
suspended coroutine stored a hook that nothing ever consulted: coroutine.lua:349 produced 0 events
where the reference produces 6.

The coroutine now carries `hook_fn`, `hook_mask` and `hook_lastline`, `co_save`/`co_restore` move them
with the rest of the interpreter state (same mechanism as `cur_fn`), and `d_sethook` routes
`(thread, fn, mask)` to the coroutine through `wb_lv_co_sethook`. Measured: 0 events -> 12.

The remaining difference is event COMPOSITION, measured side by side:

    reference  n=6   call,line,call,return,line,return
    Wua        n=12  line,return,line,return,line,line,return,return,line,return,line,line

`call` events are never fired at all: `fire_hook(L, 1, ...)` exists but has no caller, so
`debug.sethook(f, "c")` is silently a no-op on both paths. The reference's second `call` is
`coroutine.yield` (a C function) and its first is the body entry, so call events need to be raised at
both the C-call site in `wb_lv_call_value` and the Lua-function entry in each executor. The extra
`return`/`line` events in the Wua trace are the same missing symmetry seen from the other side.

Suite unaffected: 23/23 on both paths.

## 315: "call" hook events fire now (first five events match); the rest are extra

`fire_hook(L, 1, ...)` had no caller at all, so `debug.sethook(f, "c")` was silently a no-op on both
paths. It is now raised from `wb_lv_call_value`, which covers a Lua body entry and a C function alike
(the reference's two `call` events in coroutine.lua:351 are exactly those).

    reference  n=6   call,line,call,return,line,return
    Wua        n=16  call,line,call,return,line,call,return,line,line,return,return,line,call,return,line,line,call

The first five agree. The sixth must be the body's `return`, where Wua emits another `call`: our
call/return events are not paired per frame, so internal calls (metamethod lookups, the hook's own
plumbing) add events the reference never reports. Getting this exact needs the event raised at frame
PUSH and POP in each executor rather than at the single `wb_lv_call_value` entry.

Suite unaffected by the new events: 23/23 on both paths, and events.lua (which exercises the hook
machinery hardest) passes.

## 316: a coroutine.wrap handle is never collected (weak table keeps it alive)

coroutine.lua:400-418 stores a `coroutine.wrap` handle in a weak-keyed/weak-valued table, drops the
variable, collects, and asserts the entry is gone. Measured, ours against the reference:

    plain table in a weak table     collected  /  collected
    coroutine.create handle         collected  /  collected
    coroutine.wrap handle           ALIVE      /  collected     (never started)
    coroutine.wrap handle           ALIVE      /  collected     (suspended)
    coroutine.wrap handle           ALIVE      /  collected     (dead)

So it is not suspension: a wrap handle that was never resumed survives too. `cfn_wrap` returns a
CFUNCTION whose `ud` is the `wb_lv_coro *`, and the coroutine's `handle_tab` is reachable only through
that `ud` -- `wb_lv_coro` is a plain malloc'd struct the collector does not trace, so the only way the
table can stay marked is that the CFUNCTION itself is not collected. The `coroutine.create` path
returns the handle table directly and IS collected, which isolates the leak to functions whose `ud`
owns a coroutine.

Everything else in that block matches the reference exactly (f() 21, x()() 32, x() == f true, then
43 and 53), so only the collection assertion fails.

## 317: root cause -- a C function has no GC identity, so a weak-table entry holding one never dies

Item 316 measured that a `coroutine.wrap` handle survives in a `__mode="kv"` table. The mechanism is
narrower and more general than coroutines:

    value in a weak table        Wua      reference
    Lua closure                  cleared  cleared
    coroutine.create handle      cleared  cleared
    coroutine.wrap result        ALIVE    cleared
    (a global like print)        ALIVE    ALIVE      <- both, and correctly: _G still holds it

`gc_dead_this_cycle` (wb_lv_eval.c:2997) classifies only `WB_LV_TABLE` and `WB_LV_FUNCTION` as
collectable. A C function is an IMMEDIATE value -- `{ f, ud }` inside the tagged union, with no heap
object -- so it can never be "dead", and `cfn_wrap` returns exactly such a value. The entry is
therefore immortal by construction, not because anything marks the coroutine.

Severity, measured rather than assumed: NOT a leak of scale (20,000 wraps cost 1 KB) and NOT a
use-after-free (a wrap keeps resuming correctly across two full collections: 1, 2, 3). It is a
weak-table semantic gap.

The honest fix is architectural: give C functions heap identity, or give `wb_lv_func` a native body
(`wb_lv_cfunc nat; void *nat_ud;`) so `coroutine.wrap` returns a real closure the collector can
release -- the latter is a few lines in the struct plus handling in `wb_lv_call_lua`, `type()`,
`getinfo` and the mark phase, and it also makes every function-valued weak cache behave like PUC.

## 318: coroutine.wrap returns a NATIVE CLOSURE -- weak tables release it like PUC

Item 317 named the cause: a C function is an immediate value with no GC identity, so a weak table
could never drop one. The fix is in, and it is the one the note predicted.

`wb_lv_func` gained `wb_lv_cfn nat; void *nat_ud; wb_lv_value nat_keep;`. `cfn_wrap` builds such a
closure (nat = the old C entry point, nat_keep = the coroutine's handle table) and the mark phase
marks `nat_keep` for any native closure it finds. `wb_lv_call_value` UNWRAPS the closure back into a
C function value before dispatching, so the call takes exactly the C-frame path a bare C function
always took.

Measured, all three wrap states now collected like the reference, from item 316's table:

    coroutine.wrap handle   ALIVE/ALIVE/ALIVE  ->  collected/collected/collected  (never/suspended/dead)
    coroutine.lua:400-418   "C[1] is nil" false -> true, with f() 43 and f() 53 still correct
    20,000 wraps            no leak either way (1 KB), and a live wrap still resumes 1,2,3 across
                            two full collections

The unwrap is the load-bearing detail. The first attempt dispatched the native closure from inside
`call_lua_results_impl` with its own frame handling, and locals.lua went red on both paths: a
`__close` handler reached through a wrap saw a different frame chain, so `assert(msg == nil)` fired.
Routing through the C-function branch (`wb_lv_call_value`'s existing code) keeps the frame push, the
`return` hook and the error bookkeeping identical to what a C function always did.

Suite: 23/23 on both paths.

## 319: debug.getinfo(level).currentline is the FRAME's line, and "what" says "main"

Two bugs in the same table build (wb_lv_stdlib.c):

  * `currentline` used `L->curline`, which is the line the INNERMOST function is executing, so
    `debug.getinfo(2).currentline` from inside a callee reported the CALLEE's line. Measured with
    `function foo() getinfo(2) end; function goo() foo() end`: ours said 2, the reference says 7 (the
    `foo()` line) for a top-level call and 6 (the `goo` line) through a coroutine.wrap. It now reads
    the per-frame `L->flines[ix]` (which the eval path already maintains per statement), falling back
    to `L->curline` only when that slot is empty. This is what coroutine.lua:361 asserts.
  * `what` was "Lua" for the outermost chunk; the reference says "main". Identified the same way the
    traceback formatter does it -- the chunk's function is named "=chunk".

After: `lvl2 currentline=7 what=main` for the direct call and `currentline=6 what=Lua` through the
wrap, matching the reference. One difference remains in that probe: we report `name = "=chunk"` where
the reference reports nil for the main chunk.

Suite 23/23 both paths.

## 320: why the hook trace has extra events -- WUA_HOOKDBG output, read directly

`fire_hook` now prints `EV call|return name=.. line=.. nf=..` under `WUA_HOOKDBG`, next to the
existing `HC` line-hook trace. On coroutine.lua's block (a coroutine that yields once and returns),
the six reference events come out as:

    EV call   name=?      line=0  nf=0     <- no frame, no name
    EV call   name=?      line=2  nf=1     <- the body
    EV return name=resume line=2
    EV call   name=?      line=10 nf=1     <- coroutine.yield
    EV return name=yield  line=2
    EV return name=resume line=0  nf=0     <- duplicated below
    EV return name=resume line=0  nf=0     <- the same return, twice
    EV call   name=?      line=10 nf=0
    EV return name=resume line=10

Two concrete defects, both visible in that trace and neither a matter of counting:

  * `name` comes from `L->pending_name`, which is the name of the LAST indexed call, so a plain
    `coroutine.resume(co)` is reported as calling "resume" and an anonymous body as "?". The
    reference reports no name fields for these events at all (the hook only receives the event string
    and the line).
  * events fire with `nf=0` (no frame at all) and the same `return` is emitted twice, because
    call/return are raised around `wb_lv_call_value` while the resume path re-enters it.

Making this exact means firing the events where the INTERPRETER performs a call (the eval N_CALL node
and the VM's BC_CALL) rather than at the generic `wb_lv_call_value` entry -- the same site that would
also give `debug.sethook` a correct frame for the hook itself.

## 321: the hook trace is now EXACT (6 events), two defects fixed

Item 320 listed the extra events. Two changes close it:

  * The MAIN thread's per-context state was not restored across a resume. `main_env_save` /
    `main_env_restore` saved `envst` and `jmp` only, so resuming from main installed the
    COROUTINE's hook and left it installed after the yield: the trace function then fired for the
    caller's own lines (measured: events at nf=0 for `repeat until not coroutine.resume(co)`). They
    now save and restore `cur_fn` and the hook triple as well, which is the same lesson as item 311's
    `cur_fn` (per-context state means ALL of it).
  * A body ending in an explicit `return` got TWO line events: the statement's line, then the
    "implicit return" line event for `fn->endline` (the closing `end`'s line). PUC emits one. The
    implicit-return event now fires only when the body fell through (`L->body_returned`, set from
    `was_return` after the body executes).

Measured, ours against the reference on coroutine.lua:339-356:

    reference  n=6  call,line,call,return,line,return
    before     n=12 line,return,line,return,line,line,return,return,line,return,line,line
    after      n=6  call,line,call,return,line,return      <- identical

That block passes, as do the getinfo block (358-380, after item 319) and the weak-table block
(400-418, after item 318). coroutine.lua still fails somewhere later, and the failure is
STATE-dependent: block 136-222, block 224-277, the segments at 279-290 / 293-307 / 310-319 / 339-356 /
358-380 / 383-397 / 400-418 all pass on their own, and prefixes 1..222, 1..277, 1..321, 1..356,
1..419, 1..440, 1..460, 1..520 all pass, but the whole file does not. The next step is a marker-based
bisect inside the region after 520 with prints left in the file rather than prefix truncation.

Suite 23/23 both paths.

## 322: coroutine.lua's remaining failure is a DEAD `else` branch breaking the whole chunk

After item 321 every executable block and every prefix through line 520 passes, yet the file fails
right after `testing 'coroutine.close'` with a bare `assertion failed!`. Bisected to the dead code:

coroutine.lua:530-759 is `if not T then <print notice> else <~230 lines of testC API tests> end`.
`T` is the testC library, absent in this build, so the else branch NEVER RUNS -- but the chunk still
has to compile it. Measured:

    prefix 1..760 as written              -> fails (assertion, no notice printed)
    same prefix with the else branch cut  -> passes, prints the notice
    prefix with else = lines 533..600 only -> passes, prints the notice, "NO T"
    prefix with else = lines 600..759 only -> fails

So a construct between 600 and 759 poisons the compilation of the whole chunk. That region is
`T.sethook(...)` / `T.testC([[ ... ]])` calls plus `debug.getlocal(c, 0, ...)` on suspended
coroutines -- all inside the dead branch, so the failure cannot be the code running: it is the
COMPILER mis-translating the chunk (a bad jump/register decision over the far branch), and the
mis-translated chunk then executes the wrong statements at runtime.

The bare `assertion failed!` with no position is a symptom worth noting separately: at that point the
error carries no chunk/line, which is why the traceback probe pointed into a `__close` metamethod
instead of at the real site.

Next step is inside wb_lv_parse.c/wb_lv_bc.c: compile 530-759 with the else branch present and
disassemble (WUA_BCDUMP=1) looking for a jump that lands outside the if/else, then compare with the
same chunk minus the dead branch.

## 323: the dead-branch break is a PREFIX-LENGTH x SLICE interaction (matrix measured)

Item 322 narrowed the poison to lines 600-759. Carrying on with a two-dimensional probe -- keep the
real prefix 1..N, then append `if not T then print else <slice> end` -- gives:

    slice 596..626  -> passes
    slice 627..650  -> syntax error as a slice (block boundaries)
    slice 662..690  -> passes
    slice 690..703  -> FAILS      (contains a nested `return T.testC([[ ... ]])` closure)
    slice 716..721  -> passes

and the failing slice ALONE, or inside a small chunk, passes:

    the same construct standalone in its own chunk            -> passes
    `if not T then ... else <same construct> end` alone        -> passes

so it is not the construct. Holding the slice fixed and varying the prefix:

    prefix 1..222 + slice  -> passes
    prefix 1..400 + slice  -> passes
    prefix 1..529 + slice  -> FAILS with a bare "assertion failed!"
    (1..150, 1..300, 1..470 are syntax errors -- the prefixes cut mid-block)

A line hook installed just before the `if` never fires, so the chunk fails BEFORE reaching it, even
though prefix 1..529 passes on its own. In other words adding ~14 dead lines at the end changes which
statements RUN around line 139-529: the block structure the parser builds for the whole chunk is
wrong, not the code inside the dead branch.

That is the shape of a silently overflowing fixed-size array in the parser (statement lists, pending
jumps or block stack), the same class as the 8-name local declaration that used to drop names past
the eighth. The next step is to make the parser's per-block and pending-jump arrays grow (or assert
on overflow) instead of truncating, and re-run this matrix.

## 324: minimal reproducer for the chunk corruption -- capturing ONE particular local

Item 323 showed a prefix x slice interaction. Shrinking the slice to a single line and holding
prefix 1..419 fixed pins it down:

    if not T then print('NO T') else
    D = function () return C end        -- FAILS: bare "assertion failed!" around line 139
    end

    D = function () return C() end      -- FAILS
    C = function () return C end        -- FAILS
    D = function () return C, x end     -- FAILS
    C = 1                               -- ok
    C = function () return 1 end        -- ok (no capture)
    D = function () return x end        -- ok   (x is a top-level local too)
    D = function () return main end     -- ok   (also a top-level local)
    local CC = function () return CC() end   -- ok (captures a FRESH local)
    local zz = 1; D = function () return zz end   -- ok

So it is not "capture a local" and not "capture a closed local": capturing `C` specifically breaks the
chunk, while capturing `x` or `main` (both live top-level locals of the same chunk) does not. `C` is
the weak-table local from coroutine.lua:401 (`local C = {}` with `__mode = "kv"`, immediately
followed by `C[1] = x` and a collectgarbage assertion). The failure happens at line ~139, long before
either the local or the closure is reached, so the parse of the chunk is what is wrong.

One fix was applied and is correct on its own semantics, though it does NOT solve this: the parser
never popped its scoped-NAME stack when a block ended (`P->nsc`), only its `nconst` list, so a later
block's name could resolve to an earlier block's local. `parse_block_impl` now restores `nsc`.
Suite stays 23/23 with it; the reproducer still fails, so the corruption is elsewhere.

Next: compare the parser's per-local bookkeeping (`scdecl` / `pdecl` / `declnode`, the cell-identity
arrays) for the chunk WITH and WITHOUT that one closure, looking for an index that shifts when a
capture is added.

## 325: two hypotheses tested and ELIMINATED for the chunk corruption

Both were plausible and both are now measured as NOT the cause; the instrumentation stays behind
`WUA_PARSEDBG` (`PARSE ndecl=.. cdeclnode=.. nsc=.. nups=..` at end of parse).

  * `declnode` is a FIXED 512-entry array (`calloc(512)`) that is never grown while `P->ndecl` keeps
    incrementing monotonic ids, so ids past 512 lose their node silently. Measured counts: the
    reproducer chunk has `ndecl=147`, the whole coroutine.lua has `ndecl=311` -- the limit is never
    reached, so raising it to 8192 changed nothing (reverted).
  * Every other parser array is a dynamic `n/c` pair (scname/scblk/scfn/scdecl, allname/allblk/allfn,
    ups, ufline, label/goto, cname/cdep/cflag, lit) and the block stack grows; `nups=157` for the
    whole file, far below the 255 upvalue limit that IS enforced with a proper error.

What remains is that adding `D = function () return C end` in a branch that never runs changes how
lines ~139-529 execute, and that capturing `C` does it while capturing `x` or `main` does not. The
most likely remaining mechanism is the cell/box plan: a capture is what marks a local as a box, so
this is the one construct in that branch that changes the CHUNK's cell layout rather than adding code.
Next probe: print the box/cell plan (which decl ids become cells) for the chunk with and without that
line and diff it.

## 326: it is the CLOSURE that captures `C`, and it fails at the closure's own creation

Prefix 1..419 fixed, one line appended at top level:

    local zz = function () return C end          -> FAILS at that very statement
    local zz = (function () return C end)()      -> FAILS
    (function () return C end)                   -> FAILS
    local zz = 0; zz = zz                        -> ok
    local zz = function () return x end          -> ok   (x is a top-level local too)

A line-number hook on the main thread shows the last executed line as 421 (the comment after the
weak-table block), and `print` in the following code never runs, so the failure is inside the
statement that CREATES the capturing closure -- not later, and not at any code the closure contains.

The cell plan was diffed between the two variants (`WUA_PARSEDBG` now prints `CELL decl=.. line=..
name=.. t=..` for every node marked as a box): the ONLY difference is `CELL decl=142 line=401 name=C`
-- exactly one more boxed declaration, on the correct node type, with the same 206 other cells. So the
plan is right; what breaks is the closure's upvalue binding against it.

Box storage is not the limit either: `env_box_new` grows `e->boxv` geometrically and the lookup
bounds-checks (`bi < chain[i]->nbox`, wb_lv_eval.c:1593).

Next: instrument the upvalue-binding path for that one closure (name, decl id, resolved env, box
index) and compare with a closure that captures `x` in the same position -- the difference between
those two runs is the bug.

## 327: the error report itself is misleading -- traceback points into a __close metamethod

Wrapping the minimal reproducer in `xpcall(dofile, debug.traceback)` gives:

    assertion failed!
    stack traceback:
        [C]: in function 'yield'
        [C]: in function 'assert'
        @zz_iitb.lua:251: in metamethod 'close'

The wrapper file is five lines long, so `:251` is not a real line: the frame chain being reported does
not belong to the statement that failed. This is the same positionless-error symptom recorded in item
322, and it means every traceback-based reading of this bug so far (including mine) has been pointing
at the wrong place -- the failure is real, but the reported stack is assembled from stale frame slots.

So the honest state of this investigation is:

  * the trigger is precise: after coroutine.lua's line 419, ONE closure that captures the top-level
    local `C` (decl id 142) breaks the chunk; capturing `x` or a fresh local does not;
  * the cell plan is correct (only that one node gains the box bit);
  * the box machinery is unbounded and bounds-checked;
  * and the error's own stack cannot be trusted, which is why it keeps looking like a `__close`
    problem in coroutine.lua's block 136-222 when that block passes on its own.

The next step is therefore to FIX THE REPORT before chasing the cause: an assert raised while a fiber
is suspended and resumed must carry the frame chain of the raising point. Item 322 established the
same thing from the other direction (a bare "assertion failed!" with no position at all).

## 328: CORRECTION -- the failure is inside the weak-table block, not at the closure

Item 326 said the failure was at the capturing closure's creation. That was wrong, and the way it was
wrong is worth keeping: `print` statements placed immediately BEFORE the closure never ran, which I
read as "the closure statement failed". Adding prints one line earlier showed the last reachable
statement is line 417/418 (`assert(C[1] == undef)` / `assert(f() == 43 and f() == 53)`) -- i.e. the
failure is inside the weak-table block (coroutine.lua:400-418) that CONTAINS `local C`.

Re-measured with prints around each statement of that block: with `local zz = function () return C end`
appended after it, the block stops at `C[1] = x;` (its "C stored" print never runs); without the
closure the same block runs to the end. So boxing `C` changes how the block that USES `C` executes --
one statement earlier than item 326 claimed, and in the block that actually touches the boxed local,
which is a much more plausible place for a cell bug to live.

Also worth recording: my hand-written reconstruction of that block printed `type(C) == nil` for
`local C = {}`, so reconstructions of this region are not trustworthy as probes; the real file has to
be used with prints inserted, not retyped.

Rule for the next attempt: insert prints INTO the real file (copy + patch a line), never retype a block
from memory of the source listing.

## 329: ROOT CAUSE -- boxes were not GC roots, and coroutine.lua PASSES

The four-line reproduction of the whole coroutine.lua failure:

    local C = setmetatable({}, {__mode="kv"})
    do local w = function() end; C[1] = w end
    local zz = function () return C end     -- capturing C puts it in a BOX
    collectgarbage()
    print(C[1] == nil)                      -- reference: true   Wua: false

A captured local's value lives in a `wb_lv_value *` box held by `env->boxv[]` and pointed at by
closures. The collector walked NEITHER: the root scan covered globals, scopes' tables and `<close>`
lists but never `boxv`, and the closure mark covered `defining` but not its boxes. So a boxed local's
value could be swept out from under a live scope. For a weak table that shows up as entries that are
never cleared (the table had been collected, so the weak-clearing pass no longer sees it), and in
coroutine.lua it surfaced 250 lines away as the testC branch's closure capturing `C`, which boxed the
weak table and made `assert(C[1] == undef)` fail.

Fix: the root scan now marks `*env->boxv[k]` for every open scope. Boxes are only reachable through
the scope that owns them (a closure's copy is the same pointer), so that one loop covers both.

Measured: the four-line repro prints true; coroutine.lua exits 0 and prints OK on BOTH paths --
`coroutine` is the 24th file in the green set: **24/24 on AST and 24/24 under WUA_VM=1**.

Two things recorded rather than hidden:
  * marking a closure's own `upbox`/`upvals` arrays in the same change blew the C stack in pm.lua
    under WUA_VM=1 (a bytecode closure's cell array is not an AST closure's box array); that walk was
    removed, since the scope-rooted marking above already covers boxes. Upvalue CELLS of a bytecode
    closure are therefore still not marked directly -- they are reachable through the scope that owns
    them, which is the same invariant, but it needs its own test.
  * on the VM path the weak-table repro prints false even WITHOUT the capture, so the VM path does not
    clear weak entries at all. Separate defect, now isolated by the same four lines.

## 330: VM weak tables work -- a VM frame published its WHOLE register window as a root

Item 329 recorded that under `WUA_VM=1` a weak table never dropped anything (`table: false`,
`closure: false`, `wrap: false`). Cause: `bc_run_body` registers `root.n = p->maxregs` with the
collector, so EVERY register of the frame is a root for as long as the frame lives -- a temporary
written in a block stayed marked after the block ended, and no weak table could ever see it die.

That is correct-but-useless for liveness, so the dead registers are now cleared instead of the window
being narrowed (narrowing would risk under-marking):

  * `block()` emits `BC_SETTOP(save_reg)` at the end of every block with a non-zero base;
  * every statement emits `BC_SETTOP(nextreg)` after it (`stmt` wraps `stmt_do`), because a
    statement's temporaries live above `nextreg` and nothing is live there between statements;
  * `BC_SETTOP A` (previously a no-op) now nils `R[A .. maxregs)`, and `BC_CLOSE` still runs first so
    `<close>` handlers see their values.

Measured after: under `WUA_VM=1` all three weak cases clear exactly like the AST path
(`table: true`, `closure: true`, `wrap: true`), and the green set is **24/24 on both paths**.

Cost, stated plainly: one extra opcode per statement and per block exit on the VM path. It is a
computed-goto dispatch of a loop that writes at most a few nil slots, but it is not free, and a
perf run should be re-taken before calling the VM's speed unchanged.

Perf re-taken for the extra SETTOP opcodes (item 330), same machine, best of 3, `WUA_VM=1`, a loop
that allocates a 1-element table 400,000 times:

    before (cell237)  cpu 0.206 s
    after  (cell239)  cpu 0.208 s

About 1% on an allocation-heavy loop -- inside the noise of a single run, and worth re-measuring on a
call-heavy benchmark before quoting a number.

## 331: db.lua's first failure is the "large gaps in source" line trace (measured)

db.lua dies in its own `test()` helper (db.lua:19-29, the `assert(l == line, "wrong trace!!")` at :25),
first reached from db.lua:207 inside "testing line info/trace with large gaps in source". Reduced to one
case (i = j = 1) and compared against the reference:

    chunk: gsub([[
         local b = {10}
         a = b[1] X + Y b[1]
         b = 4
       ]], "[XY]", {X="\n", Y="\n"})

    reference trace: 11,1,3,4,3,4,5,12
    Wua trace:       11,1,2,5,6,12

The first and last events agree (the outer `load(s)()` line and the `debug.sethook()` line). Inside the
loaded chunk we attribute the `local b` statement to line 2 where the reference says 1, and the
multi-line `a = b[1] + b[1]` statement to lines 5,6 where the reference reports 3,4 twice -- i.e. our
line attribution over a statement whose source contains substituted newlines is off, and we emit one
event where the reference emits two.

Related, measured in the same probe: `debug.getinfo(load("a=1\nb=2\nc=3"))` reports
`lastlinedefined` 3 where the reference reports 0 for a main chunk (a main chunk has no definition
lines). Line COUNTING itself is right (3 lines for 3 statements), so this is attribution, not the lexer
dropping or doubling newlines.

files.lua's first failure is unchanged and already recorded: a `debug.getlocal` called from inside a
`__close` handler.

## 332: the db.lua blocker is per-EXPRESSION line attribution, measured three ways

Line traces for `load(src)()`, same chunk text in both engines, `debug.sethook(f, "l")` around the call
(the leading and trailing numbers are the outer harness's own lines):

    src = "a=1\nb=2\nc=3\nd=4"        ours 5,1,2,3,4,6     reference 5,1,2,3,4,6   identical
    src = "a=1\nb=2+\n  3\nc=4"        ours 5,1,2,4,6       reference 5,1,3,4,6
    src = "a=1\nb={\n 1,\n 2}\nc=4"    ours 5,1,2,5,6       reference 5,1,2,3,4,5,6

So there is NO off-by-one and no lexer drift (item 331's "+1 for b=4" was an artifact of the chunk's
substituted newlines, and the plain case proves the counter is right). The difference is that Wua fires
ONE line event per STATEMENT -- at the statement's start line -- while PUC fires one per line that
carries an instruction:

  * the continuation operand `3` on its own line: PUC reports 3, Wua reports 2 (the statement's start);
  * a table constructor's inner lines: PUC reports 2,3,4,5, Wua reports 2 then jumps to 5.

The information needed is already in the AST (`ex->line` on every node); what is missing is firing the
hook from the EVALUATOR when an expression node begins on a different line than the last event reported,
instead of only at statement boundaries (wb_lv_eval.c's statement-level `fire_line_hook` calls). That
is the change db.lua's `test()` compares against, and it is wide enough to need the full 24-file suite
as the gate.

## 333: line events are per LINE OF CODE now -- all three traces match, db.lua advances 207 -> 134

Item 332 identified the gap: we fired the line hook once per statement, at its start line. `eval_impl`
now fires it when an expression node begins on a line that has not been reported yet (every AST node
carries `ex->line`, so this is one condition at the one place all expressions enter).

Measured, the same three chunks as item 332:

    "a=1\nb=2\nc=3\nd=4"        ours 5,1,2,3,4,6   reference 5,1,2,3,4,6   identical (unchanged)
    "a=1\nb=2+\n  3\nc=4"        ours 5,1,2,3,4,6   reference 5,1,2,3,4,6   now identical
    "a=1\nb={\n 1,\n 2}\nc=4"    ours 5,1,2,3,4,5,6 reference 5,1,2,3,4,5,6 now identical

db.lua's failure moves from line 207 ("testing line info/trace with large gaps in source") to line 134,
i.e. that whole block passes now. Nothing else moved: the green set stays **24/24 on both paths**,
including coroutine.lua, whose 6-event trace assertion is exactly this machinery.

Next db.lua site: line 134.

## 334: creating a closure is not a line event -- db.lua's :134 block passes

With per-expression line events (item 333) the `local function foo()\nend` chunk traced
`4,3,2,4,3,5,6,7,5` against the reference's `4,3,4,3,5,6,7,5`: one extra event, at the line of the
function's closing `end`. Creating a closure is not executing its body, so the N_FUNC node no longer
fires the line hook (its body's lines are reported when it is CALLED).

Measured after: that chunk traces `4,3,4,3,5,6,7,5`, identical to the reference, and db.lua's block at
line 134 passes. Green set unchanged: 24/24 both paths.

db.lua's first failure is now the "large gaps in source" case again (line 207), and its trace shows the
next real difference -- with one detail that names the cause:

    reference: 11,1,3,4,3,4,5,12
    Wua:       11,1,2,3,2,5,4,5,6,12

Ours emits 5 BEFORE 4, i.e. out of source order, for `a = b[1] + b[1]` written across lines 2-4. The
line hook follows the evaluator's node visitation order, and our ADD visits its operands in a different
order than PUC emits instructions for them. Two things to fix, in this order: the operand order for line
events, and the extra event at the statement's own line (2) that the reference does not report for this
statement.

## 335: node lines run PAST the chunk's last line -- measured node by node

`WUA_HOOKDBG` now prints every node the expression-level line hook fires for (`EVNODE t=<type>
line=<n> last=<last>`). For the three-line chunk

    local b={10}
    a = b[1] + b[1]
    b = 4

the trace is `3,1,2,3,2,3,4` and the node stream contains `t=8 line=3` and `t=8 line=4` while the chunk
has only THREE lines. So the sequence numbers are not merely mis-ordered (item 334 saw 5 before 4):
some nodes carry a line PAST the end of the source.

That points at the parser's line attribution rather than at hook ordering: an `ex->line` taken from the
lexer's current token AFTER it has advanced yields the following line, so an expression that ends a
statement inherits the next statement's line. The single-line chunk above is the cleanest witness --
the reference emits one event per statement (`1,2,3`) and we emit six.

This is the thing to fix before any further hook work, because every measurement in items 332-334 rides
on `ex->line` being the line the construct STARTS on. A fix here will shift line numbers in error
messages and tracebacks too, so the gate is the full 24-file suite plus the three measured traces.

## 336: N_INDEX took its line AFTER `]` -- fixed, and a single-line statement now traces exactly

Item 335 found nodes past the end of the source. The culprit is wb_lv_parse.c's index parsing:

    } else if (tok_is(P, '[')) {
        wb_lv_next_tok(P);
        ex *idx = parse_expr(P);
        expect(P, ']', "']' expected");
        ... n->line = P->cur.line;          <-- the lexer is now PAST the construct

so `b[1]` was attributed to whatever followed it: the next token's line, which for a statement-final
expression is the NEXT statement's line, and at end of chunk a line that does not exist. The line is now
captured at the `[` itself, and the index node a method call builds (`o:m()`) gets the line of the
method name instead of 0.

Measured on the db.lua-style probes:

    "local b={10}\na = b[1] + b[1]\nb = 4"   before 4,1,2,3,2,3,5   after 4,1,2,3,5   reference 4,1,2,3,5
    "local b={10}\na = b[1] +\n 2\nb = 4"    unchanged              4,1,2,3,4,5       reference 4,1,2,3,4,5
    two continuations ("a = b[1]\n +\n b[1]")  ours 4,1,2,3,2,4,5,5   reference 4,1,3,4,3,4,5,5

So a statement on ONE line now traces identically. What remains is the reference's own per-instruction
attribution for a statement SPLIT across lines: it reports the `+` line and the operand line twice and
never the statement's first line, while an AST interpreter reports the node it is about to evaluate
(the statement line, then each operand). Matching that exactly means modelling PUC's code generation for
expressions rather than following the AST.

Suite unaffected: 24/24 on both paths. db.lua still stops in its `test()` helper, now at a later case
than line 207.

## 337: files.lua blockers -- getlocal sees "(for state)" for the CURRENT frame, not a CALLER's

files.lua dies at its own `assert(io.type(f) == "file")` (files.lua:443) because the helper at 428-438
finds no 4th `(for state)` entry. Measured directly, the same generic-for loop, asked two ways:

    inside the loop body, debug.getlocal(1, i):
        Wua  file;h;(for state);(for state);(for state);(for state);l;names
        ref  file;h;(for state);(for state);(for state);(for state);l;names;(for state)x3;i
    from a callee asking about the CALLER's frame (level 2):
        Wua  file;h;gettoclose;f                     <- the loop's entries are missing
        ref  file;h;gettoclose;f;(for state)x4

So the loop's state slots ARE recorded (eval.c builds "(for f)"/"(for state)"/"(for control)" and
"(for close)" as the 4th, exactly as files.lua:428 expects) and ARE visible for a frame looked at from
inside itself. What fails is the level -> frame walk for a CALLER: the caller's scope chain stops before
the loop's env, or the loop env's `fnid` does not match the owner the walk filters on.

The other measured difference in that listing: the reference also exposes the CALLEE's own temporaries
(`(for state)` entries of the enumerating for, and `i`) after the named locals, which we do not.

Next: instrument the loc walk (`wb_lv_eval.c` around the `chain[]` collection) to print each env it
considers with its `fnid`, its owner and its `nord`, for the level-2 query -- the env that gets dropped
is the bug.

## 338: NEGATIVE RESULT -- the scope-chain union for a caller's frame breaks getlocal entirely

Attempted fix for item 337, and it failed in an instructive way. Two variants, both measured:

  * replace the chain walk with a scan of `L->envst` (every open scope, filtered by `fnid`): the
    level-2 query returned NO names at all (`names seen:` empty), where it previously returned the
    frame's four named locals;
  * keep the chain walk and APPEND open envs belonging to the same function that the walk missed:
    still no names.

So the last lines of that function are load-bearing in a way that punishes a union:

    if (nc == 0) { chain[0] = fe; nc = 1; }
    if (nc == 0 || chain[nc - 1] != fe) { nc = 1; chain[0] = fe; }

Any chain whose LAST element is not the frame's first env is discarded down to that one env. Appending
scopes puts a different env last, so everything before it is thrown away -- which is exactly the empty
listing observed. A real fix has to place the caller's loop scopes BEFORE `fe` in the chain (or relax
that truncation), and that ordering interacts with the outermost-first iteration below it
(`for (int k = nc - 1; k >= 0; k--)`).

Both variants were reverted; the tree is clean and the suite is 24/24 on both paths. This is the state
the next attempt should start from: change the ORDER (insert the loop scopes in front of `fe`), not the
selection.

## 339: a caller's OPEN LOOP SCOPE is now reachable from getlocal (4th "(for state)" found)

Item 338's negative result pointed at the order, not the selection, and this is the version that works:
the parent-chain walk is kept, and any OPEN scope belonging to the same function that the walk could not
reach (a closure's `parent` links lead to the scopes it was DEFINED in, never to the caller's live loop)
is inserted so that the outermost scope is still emitted first.

Measured on files.lua's own helper:

    debug.getlocal(2, i) from inside `for l in io.lines(file)`:
        before: file;h;gettoclose;f                     (no loop slots)
        now:    l;(for state)x4                         (the 4th one is the file)
    io.type(4th slot) -> "file"      <- what files.lua:428-438 is looking for

Two honest caveats:
  * the listing no longer shows the frame's own named locals in the same query (the loop env is what
    `L->fenvs` records for that frame, so the frame's outer scope has to come from the parent chain and
    is still being dropped somewhere); PUC lists `file;h;gettoclose;f;(for state)x4`;
  * files.lua still fails at :443 even though an isolated replica of that construct returns a file, so
    what remains is context-dependent -- the loop's 4th slot in the real file is not a live file, or
    the value differs from the replica for a reason that needs the preceding 400 lines.

Suite unaffected: 24/24 on both paths.

## 340: getlocal now lists a caller's frame EXACTLY like the reference -- and files.lua still fails

The ordering was the whole of item 339's gap. Open scopes the parent walk cannot reach are now inserted
at the FRONT of the chain, which the reverse loop emits LAST, so the frame's own scopes come out first:

    isolated replica, inside `for l in io.lines(f)`:
        Wua  tfile;h;gettoclose;f;(for state);(for state);(for state);(for state)
        ref  tfile;h;gettoclose;f;(for state);(for state);(for state);(for state)
    same, loop inside a `do ... end` block: identical listings on both, 4th slot = "file"

Character-for-character equal, and the slot files.lua:428-438 wants is a live file.

files.lua STILL fails at :443, and the measured reason is different from what items 337-339 assumed: with
a print inserted at :442 in a COPY of files.lua, the listing for level 1 (the chunk itself) is EMPTY:

    ours: DBG 0 |                      <- debug.getlocal(1, k) returns nothing at :442
    ref:  (never reaches :442 in the copy -- the copy fails earlier, so no comparison there)

An empty listing for a frame that plainly has locals (`file`, `f`, `gettoclose`...) points at
`L->fenvs[frameno]`: the walk returns 0 immediately when that is NULL, and in a chunk this deep it is
either stale or never set. That is now the thing to instrument -- print `frameno`, `L->fenvs[frameno]`,
`fe` and `L->envtop` at :442 for each level the helper asks about.

Suite 24/24 both paths with the getlocal change in place.

## 341: files.lua -- the only frame on the stack is marked as a C frame

Item 340 left "the level-1 listing is empty" to be explained. `WUA_GLDBG` (the existing print in
d_getlocal) answers it in one run:

    files.lua copy, at :442      GL level=1 nframes=1 frameno=-1 fenv=(nil)
    working replica, same query  GL level=2 nframes=3 frameno=0  fenv=0x...

frameno is -1 because the level scan skips what it thinks are C frames:

    for (int i = L->nframes - 1; i >= 0; i--) {
        if (L->cframes[i]) continue;              /* <- the chunk is flagged here */
        if (++seen_lua == (int)level) { frameno = i; break; }
    }

A top-level chunk SHOULD be one Lua frame, so `nframes=1` is right and `frameno=-1` means `cframes[0]`
is true: the chunk's only frame is marked as a C frame in files.lua's context but not when the same
construct runs from a plain script. `wb_lv_debug_local` then walks nothing, `getlocal` returns nothing,
and the helper at 428-438 finds no "(for state)" -- which is the assert at :443.

So the remaining question is precise: what sets `L->cframes[0]` for a main chunk in files.lua? Note
files.lua drives its tests through the T library, i.e. through pcall'd calls, which is the only
structural difference from the replicas.

## 342: at files.lua:442 the stack holds TWO C frames and no Lua chunk frame

`WUA_TRACE` + `WUA_GLDBG` on the run that raises the assert:

    GL level=2 nframes=2 frameno=-1 fenv=(nil)      <- the query that fails at :442

and the frame dump earlier in the same run shows the stack shape a healthy chunk has:

    ERRV [non-existent-file: ...] at @files.lua:11
      [4] C ?:0
      [3] C pcall:11
      [2] Lua files.lua:11
      [1] C dofile:2
      [0] Lua =chunk:2

So a Lua chunk frame DOES exist at the start of the file, and by :442 the two live frames are both C
(`frameno=-1` at level 1 and 2). Nothing named `files.lua` is on the stack any more: the chunk's frame
was dropped and later C calls pushed onto the emptied stack.

Reproduction attempt that FAILED to reproduce (recorded so nobody repeats it): a plain chunk that catches
an error with pcall/xpcall and then counts `debug.getlocal(1, i)` keeps its frame --

    Wua: 2 names before and after pcall(error)/xpcall   ref: 6 names before and after

so it is not the pcall restore by itself. What is left is the io/T-library combination in files.lua
(`T` drives tests through pcall'd calls, and the block at 425 sits inside one of them).

Next instrumented step: print `L->nframes`, `L->cframes[]`, `L->fnames[]` at each `dofile`/`pcall` return
inside the copy of files.lua, and diff against the section boundaries the file itself prints -- the
first place the `files.lua` Lua frame disappears is the bug.

## 343: MINIMAL REPRODUCER -- a coroutine call destroys the resumer's frame stack

Item 342's "the chunk frame disappears" is now a three-line bug. files.lua:201-204 runs
`f = coroutine.wrap(dofile)` and calls it; by :220 the chunk's frame is gone. Reduced to:

    print("before wrap:", cnt())          -- cnt() counts debug.getlocal(2, i) names
    local w = coroutine.wrap(dofile)
    print("wrap ->", w("probes/zz_sub.lua"))
    print("after wrap:", cnt())
    local co = coroutine.create(dofile)
    print(select(1, coroutine.resume(co, "probes/zz_sub.lua")))
    print("after resume:", cnt())

    Wua:  before 1  ->  after wrap 0  ->  after resume 0
    ref:  before 3  ->  after wrap 4  ->  after resume 5

`WUA_GLDBG` says what "0" is: `nframes=3 frameno=0 fenv=0x...` before the wrap, and
`nframes=2 frameno=-1 fenv=(nil)` after it. Two frames remain and BOTH are flagged as C
(`d_getlocal` skips those, hence frameno=-1); the main chunk's Lua frame is not restored at all.
In files.lua the same thing happens between :200 and :220, and every later `debug.getlocal`
in the file then answers from a stack with no Lua chunk in it -- which is why the helper at
428-438 finds no "(for state)" and :443 asserts.

NEGATIVE RESULT (reverted): saving the frame DESCRIPTOR arrays in co_save/co_restore
(frames/cframes/fnames/flines/fnamed/fenvs for the live prefix) did NOT change the reproducer --
it stayed 0 after the wrap. So the arrays are not what is missing; the RESUMER's saved state is
not being restored after the coroutine finishes or after `dofile` inside it returns. The next
step is in the resume/completion path: the dead-coroutine and returned-value branches must call
co_restore(prev) exactly once, and `nframes`/`cframes` must be printed at each of those returns
(`WUA_GLDBG` already prints them at every getlocal).

Reverted cleanly (git checkout); suite 24/24 both paths.

## 344: resuming a coroutine from the main chunk lost the MAIN thread's FRAME STACK (files.lua :443 -> :476)

Items 341-343 chased this through `getlocal`, the scope chain and `cframes`. The actual defect is one
level up: `main_env_save`/`main_env_restore` (wb_lv_coro.c) saved `envst`, `jmp`, `cur_fn` and the hook
triple, but NOT `nframes` nor the frame DESCRIPTOR arrays. Those arrays live in the shared wb_lv, so a
coroutine resumed from the main chunk overwrote `frames[0..]`, and on return the count and the entries
belonged to the callee: `nframes=2` with both levels flagged C where the caller had `nframes=3` and its
chunk at level 0. Every later `debug.getlocal` on the main chunk then answers from a stack with no Lua
chunk in it.

Measured on the four-line reproducer from item 343:

    before wrap 1 -> after wrap 0 -> after resume 0      (broken)
    before wrap 1 -> after wrap 2 -> after resume 3      (fixed; reference 3/4/5 -- it also
                                                          exposes temporaries)

files.lua's first failure moves from :443 to :476: the entire "closing file in line iteration" section
now passes, which is what items 337-343 were chasing.

Suite unchanged: 24/24 on both paths.

## 345: files.lua:476 -- the third loop variable of an io.lines loop holds a stale 2

After item 344 the next failure is :476, and the instrumented copy names it exactly:

    for a,b,c in io.lines(file, "a", 0, 1) do        -- files.lua:474
      print(... #a=11 eqz=true b=nil:nil c=number:2)
      assert(a == "0123456789\n" and not b and not c)

`a` is the whole line (11 bytes, correct) and `b` is nil (correct at EOF); `c` is the NUMBER 2 where
the reference has nil. 2 is the SECOND FORMAT of the loop just above (`io.lines(file, 1, 2, "a")`), so
the third control variable was never assigned and kept whatever was in its register -- a stale constant
from the previous loop's format list.

What is NOT the cause (measured, so nobody repeats it):
  * `read` itself: `f:read("a",0,1)` at EOF gives line,nil,nil on both engines;
  * trailing control variables not being cleared in general: a hand-written iterator returning (1,2,3)
    then (4) prints `1 2 3` then `4 nil nil` on both engines;
  * the two loops together in a shell script (162 lines of context absent): passes.

So the difference is specific to an io.lines handle whose formats were built by an earlier io.lines in
the same chunk, i.e. the format list is per-closure but the loop variables aliase registers the earlier
loop's constants occupied. Next: reproduce with two io.lines loops over the same file where the second
returns FEWER values than it has variables, then inspect the emitted registers for the third variable.

## 346: generic-for bound only the variables the iterator RETURNED -- the rest resolved to an outer local

The bug behind item 345, in one line of `N_FORIN`:

    for (int i = 0; i < e->nlist && i < nr; i++) {
        env_set(L, fe, e->names[i], res[i]);
        env_ord_add(L, fe, e->names[i]);
    }

Only `nr` (the iterator's returned count) loop variables were declared in the body's scope, so a name
past that count did not resolve to a nil loop variable -- it resolved to an OUTER local with the same
name. Minimal case:

    local a, b, c = 7, 8, 9
    local function it(s, c) n = n + 1 if n > 1 then return nil end return 1, 2 end
    for a,b,c in it, nil, 0 do print(a, b, c) end

    Wua:  1 2 9      (c is the OUTER c)
    ref:  1 2 nil

That is files.lua:476's `c` holding 2 (the previous loop's second format) instead of nil. The loop now
declares every name in `e->nlist`, with the missing ones set to nil.

Measured after: the minimal case prints `1 2 nil` on BOTH the AST and `WUA_VM=1` paths; the whole
"io.lines with formats" section passes and files.lua's first failure moves from :476 to :531.

Suite: 24/24 on both paths.

## 347: loadfile skipped neither a UTF-8 BOM nor a shebang AFTER one (files.lua :531 -> :557)

loadfile had a shebang rule (`src[0] == '#'`) but no BOM rule, so files.lua:544-546 --

    testloadfile("\xEF\xBB\xBF# some comment\nreturn 234", 234)
    testloadfile("\xEF\xBB\xBFreturn 239", 239)
    testloadfile("\xEF\xBB\xBF", nil)

-- died with `unexpected symbol near '<\239>'`. The three BOM bytes are now blanked (not deleted, so
offsets and line numbers do not move), and the shebang test looks PAST them, because blanking turned
"\xEF\xBB\xBF#..." into "   #..." and the old check only fired on a '#' in byte 0.

Measured: the BOM cases load, files.lua's first failure moves from :531 to :557 ("loading binary file",
i.e. `loadfile` of a `string.dump`ped chunk), and the suite stays 24/24 on both paths.

## 348: loadfile could not load a dumped chunk, and f:write() stopped at the first NUL

files.lua's "loading binary file" section (554-558) writes `string.dump(f)` to a file and loadfile()s it.
Two separate defects, both measured:

  * `loadfile` had no binary check at all -- it lexed the dump as text and reported "unexpected symbol
    near '<\27>'". It now recognises the signature's first 12 bytes and goes through the same
    dump_parse/dump_reload path `load` uses (the 15-byte header's last three bytes are validated there);
  * `f:write()` used `fputs`, so it stopped at the first NUL: `h:write(string.dump(f))` wrote 5 of 53
    bytes. Read back and compared: 5 vs 53. It writes with `fwrite` and the string's LENGTH now --
    anything serialising binary data was silently truncated. (The default-output `io.write` path already
    did this correctly, which is why only the handle form showed it.)

Measured after: write/read-back is 53/53 identical, loadfile of the dump returns a callable chunk, and
files.lua's first failure moves from :531 to :577 (past the BOM, shebang and binary sections).

Suite 24/24 on both paths.

## 349: a binary chunk may follow a comment line -- loadfile looked for the signature at byte 0 only

files.lua:572-577 writes "#this is a comment for a binary file\0\n" followed by `string.dump(...)` and
expects loadfile to skip the comment line and then find the chunk. The signature check from item 348
looked at byte 0, so it fell through to the lexer ("unexpected symbol near '<\27>'" at line 2).
loadfile now records where the comment line ends (it blanks the line, keeping the newline) and looks for
the signature just past it, passing `src + bias` to the dump loader.

Measured: the comment+binary file loads and its chunk returns 20; files.lua's first failure moves from
:577 to :594.

Suite 24/24 on both paths.

## 350: loadfile ignored its ENV argument; _ENV = nil still resolves to the env table

`loadfile(file, mode, env)` is `load(chunk, name, mode, env)` with everything shifted one place, and
loadfile simply had no env handling -- the chunk always ran with _G. files.lua:592-594 (a table env) now
passes: the chunk's writes land in the table, its reads see the table, and `return _ENV` gives it back.
An explicit nil is honoured too (the argument is no longer treated as absent).

What is still wrong, measured on BOTH entry points:

    load("return _ENV", nil, "t", nil)     Wua: table: 0x...      ref: nil
    loadfile(file, 't', nil)               Wua: fails the == nil assert at files.lua:597

The name `_ENV` resolves to the synthesised env TABLE instead of the value stored under it, so a chunk
whose environment is nil cannot see nil. The sites are wb_lv_eval.c:258 (an env is a custom one only
when `v.t == WB_LV_TABLE`), :287 and :1892-1902 (all fetch `_ENV` out of `c->t`). A nil environment
needs the env to keep the raw value, not a table standing in for it.

files.lua's first failure is now :597. Suite 24/24 on both paths.

## 351: an explicitly-nil _ENV was indistinguishable from a table env

`wb_lv_env_for_value` wrapped a non-table _ENV in a scope and stored the value as `t["_ENV"]` -- but
storing nil REMOVES the key, so "the chunk's env is nil" and "the chunk's env is this table" looked the
same, and the chunk installation code fell back to `gv.as.tab = defining->t`, handing the chunk the
CONTAINER table as its _ENV. Hence:

    load("return _ENV", nil, "t", nil)     was: table: 0x...     now: nil     (reference: nil)
    loadfile(file, 't', nil)               files.lua:597 passes

The nil is stored as the nil-marker (which already exists for exactly this purpose: it is how a declared
but nil local is recorded), and the installation code distinguishes three cases: marker -> _ENV is nil,
other value -> that value, no entry at all -> the scope's own table (the table-env case).

files.lua's first failure moves from :597 to :608. Suite 24/24 on both paths, i.e. the marker change
did not disturb the many places that rely on it.

## 352: loadfile ignored MODE, and only recognised a binary chunk by its full signature

Two rules PUC applies to `loadfile(file, mode, env)` that were missing:

  * MODE was never read, so `loadfile(file, 'b')` on a text file loaded it happily (files.lua:607-608
    wants nil plus a message containing "a text chunk") and `loadfile(file, 't')` on a binary file
    tried to lex it;
  * a file is a binary chunk when its first byte is 0x1B -- PUC reports "attempt to load a binary chunk
    (mode is 't')" for `"\27 return 10"`, which is not a valid dump at all. We required the 12-byte
    signature, so that file fell through to the lexer and produced a syntax error instead
    (files.lua:609-611).

Both refusals are now produced in the right order (signature byte, then mode, then header validation):
`attempt to load a text chunk (mode is 'b')` and `attempt to load a binary chunk (mode is 't')`.

Measured: files.lua's first failure moves from :611 to :772 -- the whole run of io.open/io.lines/seek
tests between them passes. Suite 24/24 on both paths.

## 353: io.tmpfile() was a stub returning nil

    static wb_lv_value i_tmpfile(...) { return wb_lv_nil(); }

so `io.type(io.tmpfile())` was nil and files.lua:770-775 failed at its first assert. It now creates a
real `tmpfile()` handle and wraps it exactly like a successful `io.open` (registration + mark_file), so
every method and get_file() work on it: write "alo", seek("set"), read "a" returns "alo", close works.

files.lua's first failure moves from :772 to :784. Suite 24/24 on both paths.

## 354: os.date rewritten -- '!' prefix, embedded NULs, no fixed buffer, specifier validation

The old implementation was `strftime(buf[512], fmt, &tmv)` on a C string, so every one of these failed:

    os.date("!")                 -> "!"      (the UTC marker must be CONSUMED)      ref: ""
    os.date("\0\0")             -> ""       (format is a LENGTH-delimited string)   ref: "\0\0"
    os.date(rep("a", 10000))     -> ""       (result exceeded the 512-byte buffer)   ref: 10000 chars
    os.date("%"), ("%9"), ("%O") -> no error (PUC validates the specifier)          ref: raises
                                                                     "bad argument #1 to 'os.date'
                                                                      (invalid conversion specifier ...)"

The format is now walked one conversion at a time into a growing buffer (literal bytes copied as-is,
including NULs), a leading '!' selects gmtime and is consumed, and the specifier is checked against
PUC's C99 LUA_STRFTIMEOPTIONS list -- which deliberately has neither 'E' nor 'O', so `%E` and `%O` are
errors. "*t" builds the table (`year month day hour min sec wday yday isdst`).

Two traps recorded: `wb_lv_str()` takes its length from strlen, so a result starting with a NUL came
back empty until it was passed through `wb_lv_strl`; and the error text must match PUC's argument-error
form because files.lua matches it with `string.find(..., true)`.

files.lua's first failure moves from :784 to the os.time validation block (an assert inside the
`checkerr` helper; measured message: "field 'year' is out-of-bound"). Suite 24/24 on both paths.

## 355: os.time was a stub -- no date tables, and the bound check overflowed

`o_time` returned `time(NULL)` for every call, so `os.time{year=...}` ignored its argument entirely and
none of files.lua:821-830's refusals could happen. It now fills a `struct tm` from the table with PUC's
defaults (year/month/day required, hour 12, min/sec 0, isdst -1) and its three diagnostics:

    field '<f>' is not an integer      (a string, or a float with a fraction)
    field '<f>' missing in date table  (year/month/day absent)
    field '<f>' is out-of-bound        (outside INT_MIN+delta .. INT_MAX+delta)
    bad argument #1 to 'os.time' (table expected)

The delta matters: year's bound is INT_MIN+1900..INT_MAX+1900 and is checked on the RAW value, so
`year = -(1<<31) + 1899` is out-of-bound even though it fits an int.

One bug of my own, caught by measuring instead of assuming: the bound was written as
`(double)(2147483647 + delta)`, which computes the sum in INT -- for delta 1900 it wrapped negative and
EVERY date table became "out-of-bound". Written in double (`2147483647.0 + (double)delta`) it is right.

Measured: os.time(os.date("*t", t)) == t for t in {0, 1, 1000, 0x7fffffff, 0x80000000}, identical to the
reference. files.lua's first failure moves from :797 to :933. Suite 24/24 on both paths.

## 356: files.lua PASSES -- 25 of 25 official files green on both executors

`os.time` normalised its table only in the reference: PUC rewrites year/month/day/hour/min/sec/yday/
wday/isdst from the mktime-normalised `struct tm` (since 5.3.3), which files.lua:930-935 checks with
`sec = -3602` becoming 2004-12-31 23:59:58 and yday 366. Copying the fields back finishes the file:

    files.lua: rc 0, "test done on 30/11/2026, at 15:44:05, Lua 5.4"
    suite (25 files, AST):        25/25
    suite (25 files, WUA_VM=1):   25/25

The chain that got here, each step measured (items 337-356): coroutine resume losing the main thread's
frame stack -> generic-for binding only the variables the iterator returned -> BOM/shebang in loadfile ->
binary chunks in loadfile -> f:write() stopping at the first NUL -> loadfile's env and mode arguments ->
nil _ENV -> io.tmpfile's stub -> os.date's fixed buffer and missing specifier validation -> os.time's
stub and my own int overflow in its bound check -> os.time's in-place normalisation.

db.lua is the one remaining file.

## 357: full-corpus sweep -- 73 files run on both engines, 5 real gaps left

Every .lua in the official test directory was run against `wua` and against `lua54ref.exe` (the reference
build) with the same 35-45 s timeouts:

    files run:            73
    pass on Wua:          65
    fail on BOTH engines: 3   (all.lua -- needs main.lua's harness; big.lua -- "attempt to yield from
                              outside a coroutine"; heavy.lua -- times out on both)
    REAL gaps:            5

    constructs.lua   Wua TIMEOUT   ref 0        (too slow or looping; 40 s is enough for the reference)
    db.lua           Wua rc 1      ref 0        (the code-generation line-attribution item from 334-336)
    gc.lua           Wua rc 1      ref 0        (gc.lua:465)
    gc_dbg.lua       Wua rc 1      ref 0        (gc_dbg.lua:478)
    gc_dbg2.lua      Wua rc 1      ref 0        (gc_dbg2.lua:480)

The three gc files fail at the same construct and it is NOT a collection defect: the weak-table
SEMANTICS are right (a script keeping a 2^15 string key with a number value and dropping a table key and
a table value ends with exactly the string entry on both engines). What differs is the MAGNITUDE of
`collectgarbage("count")`:

    long string keys of 2^22, before -> after a full collect
    Wua:  +4100 KB -> +4 KB
    ref:  +8193 KB -> +4096 KB

i.e. the reference keeps counting the 4 MB string that survives in the weak table; our count() does not
include live interned string bytes (they live in the arena, whose bytes `gc_live_bytes` does not track).
gc.lua's asserts are written against PUC's allocator accounting, so this needs count() to report live
string storage, not a change to the collector.

That is the honest shape of the remaining work: one semantic gap (db.lua's line events), one performance
gap (constructs.lua), and one accounting gap (the three gc files).

## 358: strings are not weak-collectable -- marking them fixes count()'s magnitude

Item 357 said the gc trio's difference was accounting: ours reported +4 KB where the reference kept
+4096 KB. The cause was in the MARK phase, not in the numbers: a weak `kv` table's entries were traversed
without ever marking their STRING keys/values, so the sweep freed long strings that the table still
referenced and `collectgarbage("count")` lost their bytes.

Lua's rule is that strings are never weak-collectable: an entry keyed by a string survives any __mode, and
an entry that dies takes its string key down with it. Both halves are now implemented (a surviving entry
marks its string key/value; a dying entry marks neither), which is what makes
`a[bigstring] = 25` keep its 4 MB and `a[bigstring2] = {}` release its own.

Measured on the isolated sequence from gc.lua:460-466:

    before -> after one collect
    Wua:  +4100 KB -> +4 KB        (wrong: the surviving key's 4 MB vanished)
    now:  +8196 KB -> +4100 KB     (reference: +8193 -> +4097)

gengc.lua and gc6.lua stay green, and the 25-file suite is 25/25 on both executors. gc.lua itself still
stops at :465 -- in the file's context the string born in the current cycle survives ONE MORE cycle than
the reference's, because the sweep keeps every long string whose `gen == gc_birth_epoch` (the rule added
for "a string created during a collection is not reclaimed by that collection"). The isolated sequence,
which reaches the block with a fresh epoch, matches exactly; the file's earlier section leaves the epoch
in the other state. That one-cycle slack is the remaining difference.

(The GB diagnostic now prints str= as well: `WUA_GB=1`.)

## 359: long strings stopped being registered after the first sweep

`wb_lv_lstr_register` began with

    if (L->nlstr_dead > 0) { L->lstr_dead[--L->nlstr_dead] = NULL; return; }

so once ONE sweep had recorded a dead long string, EVERY later long string was never registered: the
sweep could not see it, its bytes were never released, and `collectgarbage("count")` stayed high forever.
Measured in gc.lua's context: the registry held 46420 dead 64-byte strings and NOT ONE of the 2^22-byte
keys the test creates (they were invisible), which is why the count never fell and :465 failed.

It now always registers the new string and only trims the dead list (the dead blocks' arena memory is
still not reused -- a free-list of long-string blocks is the follow-up that would make that reclaimable).

With this plus item 358 (marking strings held by weak tables) and the explicit-cycle epoch rule:

    gc.lua           :465 -> :477
    gc_dbg.lua       :478 (the same assert)
    gc_dbg2.lua      :480 (the same assert)
    gengc, gc6, tracegc: green
    25-file suite    : 25/25 on both executors

What remains is the `count() <= m + 1` assertion at the end of the block. It is now a SCALE question, not
a collection one: after erasing everything ours reads 1547.000 KB against a baseline m of 1543.000
(delta 4 KB) where the reference reads 61.690 against 61.116 (delta 0.635). Our absolute figure is an
arena/table estimate, 25x the reference's allocator figure, and the 4 KB delta is the granularity of that
estimate -- matching `m + 1` needs finer accounting, not a different collector.

## 360: constructs.lua is a SPEED gap, not a hang -- measured against the reference

constructs.lua times out at 120 s on both executors while the reference finishes in 1.0 s. It is not
looping: a line trace shows steady progress through `createcases` (lines 363-376), which builds
|cases[1..4]| = 5 + 100 + 4000 + 200000 entries, each entry three string concatenations plus a table and
two function calls, and then compiles and runs 204000 small chunks in the loop at 388-397.

Microbenchmarks on the same builds (AST / `WUA_VM=1` / reference):

    load() + call, 2000 chunks        12.5 us   / 10.5 us /  2.0 us
    integer arithmetic, 200k iters     0.192 s  /  0.004 s / <0.001 s
    "x"..i plus table store, 50k       1.494 s  /  0.709 s /  0.010 s
    t[#t+1] = i, 80k                  (linear: 0.128 s at 80k, so the length operator is not the problem;
                                       the reference does 80k in 0.001 s)

So the interpreter is 6x slower at compiling a small chunk and 50-150x slower at string/table work; the
bytecode VM is the lever it was built to be (arith 48x faster than the AST path, concat 2x) but it is
still an order of magnitude off the reference. This is the SPEED half of the standing goal, and it is a
long-running project rather than a defect: nothing here is wrong, it is slow.

The remaining corpus work is therefore three items of different kinds:
  * db.lua -- code-generation line attribution (semantics);
  * constructs.lua -- this performance gap;
  * gc.lua / gc_dbg.lua / gc_dbg2.lua -- the `count() <= m + 1` sub-KB accounting assert.

## 361: db.lua -- the exact failing chunk and both traces (the only remaining semantic gap)

db.lua's first failure is in its `test()` helper at the "large gaps in source" section (:193-207), and the
failing input is now identified precisely:

    local b = {10}
    a = b[1] X + Y b[1]          -- X, Y are replaced by N newlines each
    b = 4

with the expectation `{1, 2+i, 2+i+j, 2+i, 2+i+j, 3+i+j}`. Measured traces (AST and `WUA_VM=1` are
identical here, so it is not a VM/AST split):

    i=0 j=0   expect {1,2,2,2,2,3}   ref 4,1,2,3          wua 4,1,2,3          ✓
    i=1 j=0   expect {1,3,3,3,3,4}   ref 4,1,3,4          wua 4,1,2,3,2,3,4    ✗
    i=1 j=1   expect {1,3,4,3,4,5}   ref 4,1,3,4,3,4,5    wua 4,1,2,3,2,4,5    ✗
    i=2 j=3   expect {1,4,7,4,7,8}   ref 4,1,4,7,4,7,8    wua 4,1,2,4,2,7,8    ✗

Two facts fall out of that table:

  * as soon as the statement spans lines, the reference NEVER reports the statement's own line (2) -- it
    reports the operator's line and the operand's line, each twice;
  * our extra events are exactly the N_ASSIGN and N_BINOP nodes sitting on line 2, and our operand
    events are each emitted once where the reference emits them twice.

So the fix is not "which node fires" (items 332-336 tuned that) but the ATTRIBUTION MODEL: PUC's events
come from instruction boundaries after its expression code generation, which splits `a = b[1] + b[1]`
into four attributable instructions. Reproducing it from an AST needs the evaluator to emit per-operand
events around the operator rather than one per visited node -- the same shape the bytecode VM would have
if its line info mirrored PUC's codegen.

That is what stands between 65/73 and 68/73 on this corpus; the other two real gaps are speed
(constructs.lua, item 360) and sub-KB accounting (the gc trio, item 359).

## 362: perf profile of the string-building path -- where the 50-150x actually goes

Item 360 measured the whole workload; this isolates it (50000 iterations each, `WUA_VM=1` vs reference):

    store int  t[i] = i                0.006 s   / 0.000 s
    store str  t[i] = "x" (constant)   0.006 s   / 0.000 s
    read+add                           0.008 s   / 0.001 s
    concat 2 constants  "x" .. "y"     0.002 s   / 0.001 s
    s:sub(i, i+8)  (unique strings)    0.055 s   / 0.001 s     1.10 us/op
    {}  (table allocation)             0.046 s   / 0.002 s     0.92 us/op
    tostring(i)  unique                0.409 s   / 0.006 s
    tostring(1)  SAME value            0.665 s   / 0.003 s    13.30 us/op   <-- not interning
    "x" .. i                           0.884 s   / 0.006 s
    "x" .. f  (float)                  2.815 s   / 0.030 s    56.30 us/op

So table stores, constant-key stores, arithmetic and allocation are all fine (within 6-10x of C). The
whole gap is ONE call: `tostring()` of a NUMBER costs ~13 us where the reference's costs 0.06 us, and
that is independent of interning -- `tostring(1)`, the same value 50000 times, is the SLOWEST case.
String construction itself is cheap by comparison (`s:sub` 1.10 us, which allocates and interns a new
9-byte string every iteration).

NEGATIVE RESULT (reverted): replacing `snprintf("%lld")` with a hand-rolled digit loop in
`wb_lv_tostring_intern` changed nothing measurable (3.52 vs 3.60 us per tostring), so number formatting
is not the cost -- it is the `tostring` CALL path (`cfn_tostring`: getmetatable lookup, then
`wb_lv_tostring_intern`, then a strlen'd value). The next step is to instrument that function's three
pieces separately rather than guessing again.

## 363: the intern table never grew -- 300x slowdown, and constructs.lua now PASSES

PUC's string table doubles when it fills (luaS_resize / tablerehash). Wua's had a fixed 64 buckets from
`wb_lv_alloc` and never resized, so the chain length grew with the number of distinct strings: every
lookup walked it. Measured with `tostring(1)` -- the SAME value, so no allocation is involved:

    fresh table                     0.16 us/op
    after 100000 distinct strings   50.46 us/op     (reference: 0.06 us both times)

That single degradation is what made constructs.lua (204000 compiled chunks, each interning its
identifiers) time out. Implemented PUC's design: count interned short strings, double the bucket array
when the count exceeds it, rehash every chain into the new modulo, and compare the stored hash before
memcmp. The bucket array moved from arena memory to calloc so it can be grown and freed.

Measured after (VM path, reference in brackets):

    tostring(1) after 100k strings  0.16 us   [0.06]
    tostring(i) unique              0.28 us   [0.12]
    "x" .. i, 50k                   0.008 s   [0.006 s]      (was 0.884 s)
    "x" .. f (float), 50k           0.038 s   [0.030 s]      (was 2.815 s)
    t[i] = "x" .. i, 50k            0.013 s   [0.010 s]      (was 1.494 s AST / 0.709 s VM)
    constructs.lua                  14.9 s, PASSES             (was: timeout, >120 s; ref 1.0 s)

String and table work is now within 1.5x of the reference. What is left in constructs.lua is COMPILE
speed, not string speed: `load()` of a small chunk is 10.5 us against the reference's 2.0 us, and
constructs.lua compiles 204000 of them.

Suite 25/25 on both executors.

## 364: getenv() in the hot path -- a Lua call cost 1.28 us, 20x of it was getenv

The VM's Lua->Lua call was 1.28 us against the reference's 0.010 us. The frame setup itself is cheap (a
register window, a memset of the LIVE registers only). The cost was the DIAGNOSTIC SWITCHES: each was
`getenv("WUA_...")`, and getenv is a linear scan of the environment block -- measured ~0.5 us here --
executed per CALL, per INSTRUCTION (the pc-runaway check), per CLOSURE and per NEWCELL.

26 hot getenv sites in wb_lv_bc.c and wb_lv_eval.c now go through `wb_lv_env_cached(name)`, which
resolves each name once per run (a 64-entry table) and then answers from memory; the two sites that use
the VALUE rather than its presence use `wb_lv_env_str(name)`. The environment cannot change during a run,
so caching is exact.

Measured after (VM path, reference in brackets):

    call empty()            1.280 us -> 0.065 us   [0.010]
    call add(1,2)           1.280 us -> 0.055 us   [0.010]
    call with a local       1.275 us -> 0.060 us   [0.015]
    load+call chunk         5.200 us -> 2.800 us   [0.600]
    function call, AST path 5.530 us -> 0.200 us   [0.010]
    constructs.lua           14.9 s  -> 12.0 s, passes on BOTH paths (ref 1.0 s)

A Lua call is now within 6x of the reference instead of 128x. Suite 25/25 on both executors.

Remaining in that benchmark: `load()` at 1.8 us (reference 0.6) -- parsing/compiling, not execution.

## 365: speed audit across the library -- what is at parity and what is structurally off

38 micro-benchmarks, each 20k iterations (or 2k-5k where the operation is heavy), `WUA_VM=1` against the
reference. Ratio = ours/reference in us per operation:

    AT PARITY (1.0-2.5x)
      string.format 0.70 vs 0.60   string.gsub 0.5 vs 0.5      math.sqrt 0.05 vs 0.05
      gc alloc string 0.2 vs 0.2   error.catch 1.5 vs 1.5      table.sort (no cmp) 1.4x
      string.sub 2.0x   string.rep 2.0x   string.find(pattern) 2.0x   pairs 2.0x
      os.date 2.0x   closure.create 2.0x   load.small 2.0x   tonumber/tostring 2.3x
      setmetatable 3.0x   metatable.__call 3.0x   gc alloc table 3.0x

    STILL OFF, with the measured cause
      table.insert(pos=1), 2000    42 us vs 4.5 us   8.4x   no array part: every shifted
      table.remove(1), 2000        42 us vs 5.0 us   8.4x   element is a hash lookup, PUC memmoves
      string.byte(1,10)            0.40 vs 0.05      8.0x   builds a multi-value per call
      coroutine.wrap               5.40 vs 0.80      6.8x   Win32 SwitchToFiber + state save
      coroutine.resume             4.20 vs 0.80      5.3x   same
      table.sort(comparator)       300 vs 50 us      6.0x   a C->Lua call per comparison
      load+run                     6.00 vs 1.00      6.0x   parse (AST) + second pass to bytecode
      pcall.ok                     0.25 vs 0.05      5.0x   setjmp per call
      string.match(pattern)        4.0x

The three structural items, in order of payoff:

  1. TABLES HAVE NO ARRAY PART. `wb_lv_table` is a pure open-addressed hash, so `t[i]` for a sequence
     is a hash probe, `table.insert(t, 1, v)` is n probes to shift, and `#t` is cached-but-validated.
     PUC keeps a value array beside the hash, which makes all of these memmove/O(1). This is the single
     change that would close insert/remove (8.4x), the remaining table.index gap and most of the sort
     delta, and it is a real refactor: every place that walks `t->e` (pairs, next, GC mark, weak tables,
     sort, concat, tlen) must also walk the array.
  2. C->LUA CALLS STILL MARSHAL. A VM-to-VM call from bytecode is 0.065 us (near the reference's
     0.010), but a call made from C -- the sort comparator, pcall's body, a metamethod -- costs ~0.5 us
     because it goes through wb_lv_call_value's frame setup and result vector.
  3. THE COMPILER IS TWO PASSES. `load()` parses to an AST (1.8 us) and the first execution compiles
     that AST to bytecode (~3.4 us for a 5-line chunk); PUC is single-pass (0.6 us total). constructs.lua
     compiles 204000 chunks, which is why it still takes 12 s against the reference's 1 s.

Fixed this pass (items 363-364): the intern table now grows like PUC's (300x on large tables) and the
diagnostic getenv()s are cached (20x on every call and every instruction). Suite 25/25 on both executors.

## 366: string.byte allocated twice per call

`s_byte` built its result in an arena block and then `wb_lv_multi_value` COPIED it into another: two
allocations for a ten-byte read. The builder now uses a 64-value stack buffer (the copy target is the
arena block either way), so the short ranges cost one allocation: 0.40 us -> 0.30 us per call against
the reference's 0.05. The remaining difference is that allocation itself, which is inherent to returning
a multi-value here.

Suite 25/25 on both executors.

## 367: count() measured slack, not memory -- gc.lua, gc_dbg.lua and gc_dbg2.lua all PASS now

Three corrections, each measured:

 1. `collectgarbage("count")` summed `str_bytes`, which counts EVERY interned string and never falls
    (protos and the AST hold identifier pointers for the life of the state). It now sums `lstr_bytes`,
    the LONG strings only -- and those ARE swept, so they can honestly be reported as live memory.
    Absolute figure at gc.lua:477 went from 1547 KB to 128 KB (reference 61 KB).
 2. the live-table estimate used `t->cap * sizeof(kv)` (the SLOT array) instead of `t->count`, so a
    one-entry table weighed ~3.5 KB. gc.lua:477's `count <= m + 1` was failing on exactly that slack:
    delta 4 KB against the reference's 0.6 KB -> now under 1 KB.
 3. `collectgarbage()` is not reentrant: called from inside a `__gc` it now returns false instead of
    recursing (gc.lua:683-689 runs a collection from a finalizer and asserts `not res`).
    `L->gc_running` and `L->in_finalizer` already existed and were never consulted.

Result: gc.lua, gc_dbg.lua and gc_dbg2.lua exit 0 on BOTH executors ("...OK"), gengc/gc6/tracegc stay
green, and the 25-file suite is 25/25 on both paths.

Corpus standing now: of the 73 official .lua files, the only real gap left is db.lua (code-generation
line attribution, item 361); constructs.lua passes (item 364), all.lua only fails because it runs the
remaining failing file, big.lua and heavy.lua fail on the reference too.

## 368: corpus standing -- 70 of 73 official files pass; db.lua is the only real gap

Full sweep, every `.lua` in the official test directory, `WUA_VM=1`, 60 s per file:

    files      73
    pass       70
    fail        3

      db.lua    rc 1 at db.lua:25 (the code-generation line attribution of item 361)   <- the only
                                                                                          real gap
      all.lua   rc 1 at .all.lua:25 -- it RUNS db.lua, so it inherits that failure
      big.lua   "attempt to yield from outside a coroutine" -- the reference fails identically

(gc.lua, gc_dbg.lua, gc_dbg2.lua and constructs.lua, all of which were red last time, are green now:
items 364 and 367.)

The whole remaining difference is line events for a statement SPLIT across lines. PUC fires them at
instruction boundaries after its expression code generation, so `a = b[1] + b[1]` spread over three
lines reports the operator line and the operand line (each twice) and never the statement's own line;
our hook fires per AST node, so it reports the statement line and each operand once. Both executors
(AST and bytecode VM) produce identical traces here, i.e. the VM does not emit its own per-instruction
line events -- that is the piece a real fix needs: give the VM's instructions PUC-compatible line
numbers and raise the line hook from the instruction stream instead of from the AST.

## 369: db.lua's attribution rule, derived from the reference (the last gap, precisely specified)

Item 361 said "instruction boundaries after code generation". Six probe chunks pin the rule down, and it
is simpler than that: **each instruction carries the line of the lexer's position at the moment the
instruction is EMITTED**, and for `a = <binop>` the emission order is

    1. left operand's table load     at IN-INFIX time   -> the OPERATOR's line
    2. right operand's load          at POSFIX time     -> the line AFTER the operator token
    3. the binary operation itself                     -> the OPERATOR's line
    4. the store (SETTABUP/SETTABLE)                    -> the line of the last token of the expression

Verified against the reference on these shapes (line numbers are the chunk's own):

    a = b[1] + b[1]   all on line 2                    ref 2,3        ours 2,3        ✓
    a = b[1] +        <newline>  b[1]                  ref 2,3,2,3,4  ours 2,3,4      ✗
    a = b[1]          <newline>  + b[1]                ref 3,4        ours 2,3,2,3,4  ✗
    a = b              <newline> + b                   ref 3,4        ours 2,3,2,3,4  ✗
    a = f(1,          <newline>  2)                    ref 2,3,2,1,3,4 ours 2,3,1,4   ✗
    a = {             <newline>  1, <newline> 2}       ref 2,3,4      ours 2,3,4      ✓

The two failures are the same phenomenon in both directions: when the operator is on the FIRST line we
emit too few events (we never fire the ADD/store separately), and when it is on the SECOND line we emit
the statement's line where the reference emits the operator's.

So the implementation is a compiler change, not a hook tweak: the bytecode compiler must assign every
instruction the line PUC derives above (our VM already raises the line hook per instruction in `NEXT()`,
so once the assignment matches, the traces match on the VM path automatically), and the AST evaluator
must stop firing its per-node hook when the chunk runs as bytecode. That is the whole of db.lua.

## 370: PUC's line attribution implemented in the AST evaluator -- all four gap shapes now match

Item 369 derived the rule; this implements it. Three changes, all in the statement/expression hooks:

  * an assignment whose VALUE is a binary or logical operator no longer reports the statement's line
    (the reference's store carries the expression's last token, and nothing carries the statement's
    first line once the expression spans lines);
  * N_BINOP suppresses its LEFT operand's line event -- in the reference that operand's load is emitted
    at infix time and carries the OPERATOR's line, which the binop's own entry event already reported;
  * after the operation the binop reports the operator's line (the ADD) and then the RIGHT operand's
    line (the store), which is where the reference's SETTABUP sits.

Measured on the four shapes from db.lua's "large gaps in source" block:

    i=0 j=0   ref 4,1,2,3       wua 4,1,2,3        ✓
    i=1 j=0   ref 4,1,3,4       wua 4,1,3,4        ✓   (was 4,1,2,3,2,3,4)
    i=1 j=1   ref 4,1,3,4,3,4,5 wua 4,1,3,4,3,4,5  ✓   (was 4,1,2,3,2,4,5)
    i=2 j=3   ref 4,1,4,7,4,7,8 wua 4,1,4,7,4,7,8  ✓   (was 4,1,2,4,2,7,8)

That block is exactly where db.lua used to fail. It now fails ONE ASSERT LATER with a different symptom:
the expected list runs out and we emit one more event, coming from a SECOND evaluation of the binop's
right operand (`EVNODE t=8 line=4` twice, once before and once after the following statement). That is a
duplicate-evaluation bug in the assignment path, not line attribution, and it is the next thing to find.

Suite 25/25 on both executors with the change in place.

## 371: a chunk never reports its end line -- db.lua's "large gaps" section now passes

A chunk whose source ends with a newline (or a whitespace-only line) fired ONE EXTRA event at the
phantom line after the last statement:

    local b={10}\na=b[1]+b[1]\nb=4\n      wua 4,1,3,4,3,4,5,6      ref 4,1,3,4,3,4,5

The implicit-return event (item 321) used `fn->endline`, which for a CHUNK is the line the source ends
on -- the reference's main chunk never reports that. It is now skipped when `fn->chunkroot` is set.

Result: db.lua's "large gaps in source" block -- the case that had blocked the file since item 324 --
passes entirely, and its first failure moves to the `local function foo()\nend` chunk at :134, where the
reference emits one event we do not:

    local function foo()\nend\nfoo()\nA = 1\nA = 2\nA = 3
    wua 4,2,3,4,5,6      ref 4,2,3,2,4,5,6

That extra event sits immediately after the function's `end` (line 2) and before `foo()` (line 3), so it
is the CLOSURE/store pair PUC attributes to the `end` line; firing the statement's own line there is
wrong (it reported 1, not 2). One event away from db.lua.

Suite 25/25 on both executors.

## 372: db.lua's line-trace section PASSES -- the remaining gaps were loop/if/function exit lines

Item 371 left one event missing in `local function foo()\nend`. Chasing it found five separate
attribution rules the reference applies that we did not, each measured against `lua54ref`:

  * a FUNCTION reports its `end` line for an implicit return -- the gate tested `fn->chunkroot`, which is
    set for EVERY closure parsed from a chunk (it is how upvalues resolve), so the event fired for none
    of them. It now tests `defline > 0` (a chunk's is 0). `local function f()\nend\nf()` -> 2,3,2 ✓;
  * a GLOBAL function statement (`function g() ... end`) reports the `end` line and then the statement's
    own line (`2,1,3,2`); a LOCAL one reports only the end line (`2,3,2`). Both shapes now match;
  * an `if` with an ELSE branch did not report the `end` line -- only the then-branch did
    (db.lua:145 expects {2,5,6});
  * a WHILE loop reports the `end` line when the condition finally fails (1,2,3,4,3,4,3,5) but NOT when
    a `break` left it (1,2,3,6);
  * FOR loops never reported it at all, and the parser never even RECORDED `endline` for them:
    `parse_loop_body` set `P->endline` and both for-paths dropped it (db.lua:178 and :183 end with it).

Result: db.lua's entire line-trace section -- the block that had blocked the file since item 324 -- now
passes on both executors, and the file's first failure moves from :25 to :222, which is a different
feature entirely (not line tracing).

## 373: a `do` block has no instruction, so its line is not in activelines

db.lua:214-223 checks `debug.getinfo(f, "L").activelines` has NO extra lines. A bare `do ... end` was
counted as active; the reference's set skips it (there is no instruction on the `do` line -- the same
reason the line HOOK never fires for N_DO, item 333). Split out of the N_WHILE/N_REPEAT case in the
parse-time activelines walk.

Measured on a probe with a do-block inside an if inside a function:

    ours: 4,6,8,9,10,12,13,14,16,17,18        reference: 4,6,8,9,10,13,14,16,17,18

(the 12 is the `do`). Identical now. db.lua still stops at :222 on a different checkactivelines case, so
there is at least one more line-set difference; suite 25/25 on both executors.

## 374: db.lua's activelines block passes; getlocal's level and thread forms

Three more, each found by the file advancing:

  * the CHUNK's own activelines were never built (the chunk's function object is made by the HOST after
    parsing, while `parse_funcbody` builds them only for nested functions), so `debug.getinfo("L")` fell
    back to "every line from linedefined to lastlinedefined": `load("\n\n return 1")` reported 1,2,3
    where the reference reports only 3 (db.lua:248-252, one case per gap size). `wb_lv_root_activelines`
    now walks the root with the same al_walk the parser uses, and the host installs the result;
  * `debug.getlocal(level, i)` with a level past the last Lua frame returned nil instead of raising
    "level out of range" (db.lua:259); d_setlocal got the same treatment;
  * `debug.getlocal(thread, f, i)` -- the THREAD form -- was parsed as (level, index), so
    `debug.getlocal(co, foo, 1)` answered nil (db.lua:270). The thread now shifts the arguments, and the
    function form answers from the proto's parameter names.

db.lua's first failure moves :222 -> :286 (negative indices in getlocal, i.e. varargs), so the whole
active-lines block and the parameter-name block now pass. Suite 25/25 on both executors after each step.

## 376: getlocal's negative index = varargs, and the failed attempt worth recording

`debug.getlocal(1, -i)` addresses the frame's varargs: ("(vararg)", value), and nil past the last one
(db.lua:285-288). Implemented off a NEW `fn->isvararg` (the parser's N_FUNC `op` flag had never been
copied to the closure).

FIRST ATTEMPT, MEASURED WRONG: I also gated the call path's `nva = nargs - nparams` on `isvararg`, to
stop `foo(10)` leaving 10 visible as a vararg. That turned `vararg`, `calls` and `files` red on BOTH
executors (22/25) -- the count is load-bearing elsewhere. Reverted; the gate now lives in getlocal's
VIEW of the list (a non-vararg frame answers nil), which is where db.lua:278 actually asks. 25/25 again.

db.lua: 286 -> 292, which wants setlocal on a negative index of an OUTER frame (level 2): frame
descriptors do not expose each frame's vararg list, only the running frame's, so that is next.

## 377: per-frame varargs, the hook's own frame, and getregistry

* per-frame VARARG lists: `debug.setlocal(2, -1, x)` must reach an OUTER frame's vararg and answer
  "(vararg)" (db.lua:292-295). Frames kept flines/fnames/fchunks in parallel 512-arrays but no vararg
  list; `L->fvas[]`/`fvan[]` are now filled when the callee's varargs are set up, and only for a VARARG
  function (so `foo(10)` still answers nil). db.lua: 292 -> 312;
* the hook's OWN frame is named "hook" (name "?"): `debug.getinfo(1).namewhat == "hook"` and the
  traceback row `file:line: in hook '?'` (db.lua:312-314). FIRST ATTEMPT renamed the frame through
  `pending_name`, which renamed the C CALLER too -- locals.lua's `return hook` / `return sethook`
  comparison went red. The override now lives in getinfo's view and in the traceback's innermost row
  when `in_hook`. ALSO: `debug.traceback()` with no message began with a bare newline, so its second
  line was "stack traceback:" instead of the first frame; fixed (an empty message adds no line);
* `debug.getregistry()` was a stub returning nil: `_HOOKKEY` now exists as a weak-keyed table
  (db.lua:328). db.lua: 312 -> 337.

OPEN DEFECT, measured: `debug.gethook()` must return (hook, "crl", 0) (db.lua:336-337) and now does, but
a THREE-VALUE return from inside a hook CRASHES the process (0xC0000005) -- `wb_lv_multi_value` called
while `L->in_hook` is set, with the test's hook also running `collectgarbage()`. Reverted to a
single-value return so db.lua stops at :337 instead of dying; the multi-value form is committed nowhere.
Given the default mask also has to be "crl" for that assert, both go together.

Suite 25/25 on both executors with everything above in place.

## 378: debug.setlocal crashed the process for ANY real write; gethook's three values

The "gethook 3-value return crashes inside a hook" from item 377 was WRONG. Reducing db.lua:331-395 to a
standalone file and bisecting gave the true reproducer:

    local function q() local x = 5; print(debug.setlocal(1,1,'z'), x) end q()      -- 0xC0000005

No hook, no GC, no gethook. `wb_lv_debug_local`'s WRITE branch returned 1 without ever setting `*name`,
and d_setlocal then did `wb_lv_intern(L, nm, strlen(nm))` on NULL. Every real `debug.setlocal` crashed;
non-existent indices "worked" because they took the 0 return first. The write branch now reports the
name (and the value if asked). `debug.setlocal(1,1,'z')` -> n=x x=z.

With that fixed, gethook's 3-value return was committed: (hook, "crl" in PUC's bit order, 0) -- the
crash had nothing to do with multi-value returns. db.lua: 337 -> 359.

`debug.getinfo().nups` was a CONSTANT `fn ? 1 : 0`; it now reports `fn->nup`. db.lua:359 asserts a
caller has nups == 2 and we said 1. db.lua: 359 -> 398.

MEASURED, next: the call hook does not record what PUC records at :398. Inside a hook `debug.getinfo(2)`
resolves to the wrong thing: every level reports the HOOK's own closure as `func`, and a traceback taken
inside a hook shows NO hook row at all (`nf=3: chunk, g, [C] traceback`) -- i.e. the hook body runs
without a frame row of its own, so the in_hook level adjustment in getinfo points at its caller. That is
the next defect: hooks need their own frame, and then the adjustment must be dropped.

Suite 25/25 on both executors.

## 379: what getinfo reports inside a hook (and the call hook's callee)

Three separate wrong answers, measured against lua54ref on the same probe:

  * level 1 inside a hook said what="C": the hook's row is reached through the C trampoline that fired
    it, so `cframes[idx]` was set. It is now described from L->hook_fn (what="Lua" for a Lua hook), which
    makes the whole level ladder match the reference: L1 Lua/hook, L2 Lua/g, L3 main/chunk;
  * `func` came back as the HOOK's closure at every level. For a CALL event the callee has no frame yet
    (the event fires before the push), so L->hooking_fn now carries it and getinfo(2) resolves from
    there -- and only the ORIGINAL call sets it: the hook's own invocation runs with in_hook set and was
    overwriting it with the hook. Verified with db.lua:398's own set: `a[assert]`, `a[g]`,
    `a[debug.getlocal]` truthy, `a[print]` nil -- identical to the reference;
  * a call to a C function can leave the resolved index below zero, and the callee was resolved AFTER
    the bounds check, so getinfo(2) returned nil (db.lua:345 "table index is nil"). Resolved first now.

db.lua: 398 -> 403.

BLOCKED, and it is architectural: db.lua:403-413 requires `debug.getlocal(0, i)` to expose PUC's own
C-stack slots as "(C temporary)" (it asserts v == 0 then v == 2, then `select(2, debug.getlocal(2,3)) ==
1` for a temporarily-registered C argument). Those are PUC's internal stack slots for the running C
function; this engine's C functions receive an argument ARRAY and keep no equivalent slot image, so the
values cannot be reproduced without inventing numbers. Recorded as a divergence, not passed.

Suite 25/25 on both executors.

## 380: io.popen was a stub; the benchmarks-game ports found it

External corpus step: the Computer Language Benchmarks Game's Lua programs, run through both engines.
nbody (Mike Pall's port) gives byte-identical output, 0.02 s against the reference's 0.01 s. binary-trees
died on `handles[i+1]:read "*a"` -- it forks worker processes with io.popen, and io.popen returned nil.

io.popen is now a real pipe: `_popen(cmd, mode)` (the mode is still validated first, as files.lua:727
requires), the handle is built exactly like io.open's so every file method works, and every close site
routes through `f_close_any`, which calls `_pclose` for a registered pipe and `fclose` otherwise (fclose
on a pipe leaks the child and loses its status). Verified: io.type(file), read "l" returns the child's
line, close returns true; suite 25/25 on both executors.

Also measured, in the HARNESS (not the library): the lua stand-alone sets `arg[-1]` to the interpreter
itself, and binary-trees rebuilds its own command line from `arg[-1] .. arg[n]`. Without it the child
command began with the word "nil" -- `'nil' is not recognized as an internal or external command`. The
scratch runner now sets arg[-1] = its own path, and binary-trees then produces output byte-identical to
the reference (5 lines, all stages) at 0.63 s against 0.21 s for the reference when forking workers.

## 381: a closed FILE* could be wrapped by a stale handle (use-after-close hardened)

Hunting the bucket-layout failure (docs/perf-research.md) found a real memory-safety hole on its own: a
handle table keeps `f` as an integer, and NOTHING invalidated that table when the stream was closed by a
different path. The C runtime hands the same FILE* address to the next io.open, so an old handle then
reads, writes or closes the NEW stream -- fwrite on an already-freed FILE* silently discards data (which
is exactly the shape of the failing dump: it was written to the right pointer, closed, and the file came
back empty).

Now: every handle table is registered when created (`handle_register`, io.open / io.tmpfile / io.popen)
and unregistered on close (`handle_forget`), which zeroes that table's `f` and sets `closed`. Verified:
suite 25/25 on both executors with the 16-slot baseline; the WUA_IODBG trace shows `OUT set f=X`,
`WR to=X`, `CLOSE f=X` consistently.

It does NOT explain the 4-slot bucket failure -- files.lua:567 still fails with 4 slots -- so that
hypothesis is eliminated too. Kept because the hole was real and unguarded.

## 382: the VM now records call frames (tracebacks had none)

`bc_run_body` never touched `L->frames[]`/`L->cframes[]`/`L->nframes`, so every traceback under `WUA_VM=1`
was `--- frames (0) ---`: `debug.traceback`, `xpcall` with a handler and error levels all saw an empty
stack. Measured before/after on a 6-deep recursive error: one frame (`4`) -> `2,2,2,2,2,2,2,2,4`.

Recording all ten metadata slots cost 27% of every call (0.120 -> 0.153 us/call, nbody 0.13 -> 0.18 s), so
the frame records FOUR stores only -- `cframes`, `frames`, `flines`, `nframes` -- and a VM frame is always
a Lua frame, so the name/where/chunk are derivable from `frames[]`. Cost at four stores: 0.123 us/call
(+2.5%), nbody 0.13 s.

Known divergence, recorded rather than hidden: in the deep-recursion probe our VM traceback has ONE extra
outermost row (`...,4,1`) that PUC does not print. Suite 25/25 both executors; `pcall` messages identical.

## Milestone: the bytecode VM now matches the AST on the WHOLE official corpus

Ran all 72 top-level files of lua-5.4.8-tests (all files except `all.lua`, which the reference also fails)
under both executors with the same binary:

    AST:  70/72      VM (WUA_VM=1):  70/72     -- the SAME pass set

That is new: before this stretch the VM refused `repeat`, nested calls, trailing-call arguments and
trailing method calls, so large parts of the corpus never reached it.

The two failures are known and unchanged:
  * `db.lua:403` -- `debug.getlocal(0, 1)` must answer `("(C temporary)", 0)`; ours raises "level out of
    range". This is the one remaining REAL divergence from the reference in the corpus (PUC passes db.lua).
  * `big.lua:56` -- "attempt to yield from outside a coroutine": the reference fails identically, so this
    is a corpus/harness artifact, not a defect.

Per-call cost is the remaining performance gap (call0 0.093 us against PUC's 0.017, i.e. ~45 ns per call);
ablating the prologue showed the register-window memset is ~10% of that, the vmroot publish ~2%, and the
frame push nothing measurable, so the rest is spread across the C call itself and argument copying.

## 383: debug.getlocal(0, i) -- C temporaries (db.lua 403-408 now pass)

Level 0 is the running C function. PUC exposes its stack slots as `"(C temporary)"`: slot 1 is the first
argument, slot 2 the second, and 0 or nargs+1 answer nil. Implemented (bounded by nargs, so it cannot
misreport):

    debug.getlocal(0,1) -> "(C temporary)", 0
    debug.getlocal(0,2) -> "(C temporary)", 2
    debug.getlocal(0,3) -> nil
    debug.getlocal(0,0) -> nil

db.lua now fails at :411 instead of :403.

Divergence recorded: when getlocal is reached from ANOTHER C function, PUC's level 0 is that function's
frame; ours is always getlocal's own. Not exercised by the corpus.

## Next gap: PUC's temporary SLOT NUMBERING (db.lua:411-419)

    function f()
      assert(select(2, debug.getlocal(2,3)) == 1)   -- the caller's `(a+1)` temp
      debug.setlocal(2, 3, 10)                      -- ... and it must become 10
      return 20
    end
    function g(a,b) return (a+1) + f() end
    assert(g(0,0) == 30)

The temporary IS reachable -- adding a register-window fallback returned `("(temporary)", 1)`, just at
index 4 where PUC says index 3 -- because our compiler parks `(a+1)` in a different register than PUC does
(disassembly of g: `ADDI 3, 0, 1` then `ADD 2, 3, 4`, where PUC's g puts the same temp in slot 2).

So the fix is not in the debug library at all: register allocation would have to match PUC's slot numbering
(temp allocated at nextreg, result written over the first operand) before a hard-coded index can agree.
Reverted the fallback; `L->fregs[frame]` (the frame's register window pointer) is recorded per frame and
stays, since any such attempt needs it. Suite 25/25 both executors.

## db.lua:411-419 -- measured, and what it actually needs (attempt reverted)

Ran the same shape under the reference to get its exact answers:

    local function f() for i=1,6 do local n,v = debug.getlocal(2,i) ... end return 20 end
    local function g(a,b) return (a+1) + f() end        g(0,0)

    PUC:  1=a:0  2=b:0  3=(temporary):1  4=nil  5=nil  6=nil
    ours: 1=(temporary):0  2=(temporary):0  3=(temporary):1  4=(temporary):function  5=nil  6=nil

So there are TWO separate gaps, and only one of them is about numbering:

  * NAMES: for a BYTECODE frame, `wb_lv_debug_local` does not resolve the declared locals at all, so
    even the parameters come back as "(temporary)". The AST path names them correctly.
  * BOUND: index 4 must be nil. Ours returns the callee's register (the closure being called), because the
    bound is "the whole register window" rather than the frame's active top.

Getting the VALUE at index 3 right needed the compiler to allocate the way PUC does (left operand into the
destination register), and that change alone was measured NEUTRAL on the micro-benchmarks while turning
errors.lua red (24/25), so it was reverted rather than kept for a debug-library win. Suite is 25/25 both
executors again.

Next attempt should do it in this order: (1) make debug_local resolve names/values for bytecode frames,
(2) track the frame's active register top so an out-of-range index answers nil, and only then (3) worry
about matching PUC's exact slot numbering.

## 384: debug.getlocal inside BYTECODE code answered nil for everything

`wb_lv_debug_local` resolved locals by walking the frame's env chain. A bytecode frame has no env -- its
locals ARE registers -- so `debug.getlocal(1, i)` inside VM code returned `nil` for every index, including
the function's own parameters:

    local function f(x, y) local z = x + y local out = {} ... getlocal(1, i) ...

    PUC:  x=3 y=4 z=7 out=table ... (for state)=5
    AST:  x=3 y=4 z=7 out=table ...
    VM:   nil=nil nil=nil nil=nil nil=nil nil=nil      <- before
    VM:   x=3 y=4 z=7 out=table ...                    <- now

Now the bytecode branch reads the proto's `rname[]` (slot -> declared name, filled by `declare()`) and the
frame's register window (`L->fregs[]`), for reads AND for `debug.setlocal`. Bounded by the declared names,
so an index past the last local still answers nil (PUC reports one extra row for a generic-for's hidden
state; ours answers nil there, recorded as a divergence).

Suite 25/25 both executors. db.lua still fails at :411, which needs the frame's ACTIVE TOP (next step), not
names.

## Why the PUC-matching codegen turned errors.lua red (diagnosed)

Re-applied the dest-propagation change (left operand compiled into the destination register, which is what
puts a temporary in the slot PUC's `debug.getlocal` index names) and traced the failure instead of guessing:

    errors.lua:40  assertion failed!
    failing call   checksyntax("syntax error", "", "error", 1)   ... at the line where
                   checksyntax("'aa'", "", "'aa'", 1) was reached
    msg            [string "syntax error"]:1: syntax error near 'error'
    expected       [string "'aa'"]:1: unexpected symbol near ''aa''

The message for `load("'aa'")` came back stamped with the PREVIOUS chunk's name AND token. On the current
tree (`load` of four bad chunks in a row, compared with the reference) every message is correct and
identical to PUC:

    1: [string "syntax error"]:1: syntax error near 'error'
    2: [string "'aa'"]:1: unexpected symbol near ''aa''
    3: [string "1.000"]:1: unexpected symbol near '1.000'
    4: [string "while << do end"]:1: unexpected symbol near '<<'

So the codegen change corrupts the pending error TEXT (a stale chunkname and token survive into the next
`load`), which is why the symptom looked like a syntax-message problem rather than a codegen one. That is
the thing to fix before db.lua's temporary indices: the error buffer must be reset per `load`/parse, and the
bytecode compiler's `bc_err` path must not scribble on the parser's message.

Reverted; suite 25/25 both executors, tree clean.

## 385: a new chunk starts with a clean error state

`load` installed the new chunkname and parsed, but left the previous error text in `L->err` and
`L->has_err` in place. Clear them per load. Suite 25/25 both executors; no behaviour change measured on the
corpus (it is a hygiene fix -- the failure that led here turned out to be something else, see below).

## The dest-propagation codegen corrupts ARGUMENT registers (characterised, not fixed)

Retried the "left operand into the destination register" change on top of the error-state fix and traced
what `checksyntax` actually receives. The failing call is

    checksyntax("'aa'", "", "'aa'", 1)

and inside the function:

    prog  = "syntax error"      <- the PREVIOUS call's program text
    token = "'''"              <- mangled

i.e. the callee's ARGUMENTS are stale/mangled, not the error buffer. So the change breaks argument
register layout for a call whose argument expression needs a temporary -- a real VM codegen bug, and the
reason errors.lua went red. That is what has to be understood before db.lua's temporary slot indices can be
pursued: `compile_args` hands every argument its own register from `base+1`, while dest propagation lets a
nested expression write into the destination register, so the two schemes can disagree about where the next
argument goes.

Reverted the codegen change; kept the error-state clear. Suite 25/25 both executors.

## 386: why dest propagation broke errors.lua -- BC_CONCAT takes a RANGE

The regression was pinned by reproducing it in nine lines: a function with
`if not string.find(token, "^<%a") and not string.find(token, "^char%(") then token = "'"..token.."'" end`
returned `'` + `'` + `'` for EVERY token -- `'''` regardless of input. So `"' "..token.."'"` had lost its
middle operand.

Cause: `BC_CONCAT` is a RANGE operator (PUC's OP_CONCAT A B C concatenates R[B]..R[C]), so its operands must
be CONTIGUOUS and must not include the destination. Compiling the left operand into the destination register
(which is exactly what dest propagation does) broke that: the range started at the destination and swept
registers that had nothing to do with the expression.

Fix: dest propagation skips `T_CONCAT` and falls back to the old path, which allocates both operands in
order so they stay contiguous.

Now shippable, and it is what db.lua needs (our temporary lands in the slot PUC's index names):

    suite 25/25 on BOTH executors, including errors.lua
    benchmarks unchanged: binarytrees 12 0.34 s (PUC 0.30), spectralnorm 300 0.62 s,
    fannkuchredux 9 0.58 s, nbody 0.12 s

db.lua still stops at :411, which needs the frame's ACTIVE TOP (step 2) -- the numbering is right now.

## 387: bytecode frames expose ONE in-flight temporary by stack index

With PUC-matching register allocation in place (item 386), `debug.getlocal(level, i)` now reports a bytecode
frame's in-flight temporary at the index PUC uses, and nil beyond it. Measured against the reference on the
exact shape db.lua uses:

    function g(a,b) return (a+1) + f() end        -- getlocal(2, i) from inside f
    PUC:  1=a:0  2=b:0  3=(temporary):1  4=nil  5=nil  6=nil
    ours: 1=a:0  2=b:0  3=(temporary):1  4=nil  5=nil  6=nil     (bytecode frame)

Bound: the declared-local slots plus one. `debug.setlocal` writes the same slot, which is what db.lua:413
needs to turn `(a+1)` into 10.

Suite 25/25 both executors.

## db.lua's chunk is refused by the compiler, so it runs on the AST

db.lua still stops at :411 for a reason that has nothing to do with the debug library now:

    BC: FIRST refusal node type 12 (line 382) nextreg=1 nloc=0 ncode=1 depth=1
    BC: FIRST refusal node type 21 (line 381) nextreg=15 nloc=15 ncode=1206 depth=0
    BC: compile=0

node 12 is N_TABLE, refused inside a nested proto that has no locals of its own (nloc=0) at db.lua:382.
Because the whole chunk is refused, db.lua runs on the AST evaluator, whose frames have no register window,
so the temporary index has nothing to read. Compiling db.lua is therefore the prerequisite for it to pass
under either executor -- worth chasing on its own, since a table constructor at nloc=0 is a small shape.

## `{...}` compiles (validated), but compiling it exposes an events.lua bug

Implemented a trailing vararg item in a table constructor: `BC_VARARGS` copies the varargs into a register
block and publishes the count (`last_n = va_n`), then `BC_SETLIST` appends that many from index pos+1.
Verified against the reference on the shapes that matter:

    local function f(...) local t = {...} return #t, t[1], t[3] end   f(1,2,3) -> 3 1 3,  f() -> 0 nil nil
    local function g(a, ...) local t = {a, ...} return #t, t[2] end   g(9,8,7) -> 3 8
    local function h(...) local t = {...} t[#t+1]=99 ...              h("a","b") -> a,b,99

All identical to PUC on bytecode. NOT shipped: with `{...}` compiling, events.lua's chunk reaches the VM and
`events.lua:15` now fails (metatables) where the chunk was previously refused and ran on the AST. That is a
separate VM bug, but until it is found, shipping this turns the suite gate red, so it is reverted with the
implementation recorded here for a re-apply.

db.lua's next refusal, measured: node 21 (N_FUNCSTAT) at db.lua:467 --
`function a:f (a, b, ...) local arg = {...}; local c = 13 end`. The compiler has NO `case N_FUNCSTAT` at
all, so every `function NAME(...) ... end` statement refuses the chunk. Implementing it (`NAME = <closure>`
through the same store path N_ASSIGN uses, plus a leading `self` for the `a:f` form) is the next real step
and would unblock a lot more than db.lua.

## 388: `{...}` ships; `_ENV` rebinding refuses the proto

Two things landed together, suite 25/25 on both executors:

* `{...}` in a constructor: `BC_VARARGS` copies the varargs into a register block and publishes the count
  (`last_n = va_n`), `BC_SETLIST` appends that many from `pos+1`. Verified against PUC: `f(1,2,3) -> 3 1 3`,
  `f() -> 0 nil nil`, `{a, ...}` with `g(9,8,7) -> 3 8`, `{...}` then `t[#t+1]=99 -> a,b,99`.
* With `{...}` compiling, events.lua's chunk reached the VM and `events.lua:15` failed, because the VM
  resolves globals against ONE table while events.lua:10 rebinds `_ENV = setmetatable({}, {__index=_G})` and
  then requires `X = X+10` to write the new table (30) while `_G.X` stays 20. A statement that assigns or
  declares `_ENV` now refuses the proto, so the chunk runs on the evaluator, which does consult the binding.
  That is parity by construction rather than a VM bug hidden by the AST.

## The funcstat base-resolution bug that keeps db.lua off the VM (patch saved, not applied)

`function t.f(...)` / `function a:f(...)` resolve the base through a local/global/else ladder that tests
`e->e1->i < 0` to recognise a global. A freshly spawned `N_NAME` carries `i == 0`, so an ordinary global base
took the FAILURE branch and refused the whole chunk. With the ladder replaced by the normal name resolution
(`expr(s, e->e1, -1)`), measured:

    db.lua  BC: compile=1 ncode=3337        (was compile=0, refusal at line 467)
    db.lua  runs to :44 on the VM           (was :411 on the AST, chunk refused)
    probe   15 / 42 / p / 3 identical to PUC (`function a:f`, `function t.g`, `function plain`, method)

Not applied because it makes two more chunks reach the VM and they hit real bugs there:

    bitwise.lua:176  assertion failed      (`bit.lrotate` -- `return a & 0xFFFFFFFF`)
    calls.lua        exit 3221225477       (0xC0000005, segfault)

Both files pass on the AST. The shape reproducer for bitwise (`function bit.lrotate`, `function lr`,
`x & 0xFFFFFFFF`, `(x<<3)|(x>>29)`) is identical to PUC on both executors, so the trigger is elsewhere in
that file. The diff is in `docs/patches/funcstat-base-resolution.patch`; apply it once those two are fixed.

## 389: compiled functions report their real defline/endline

`L_CLOSURE` hardcoded `fn->defline = 0; fn->endline = 0`, so every function created on the bytecode path
reported `linedefined = 0` and `lastlinedefined = 0` while PUC reports the real lines:

    local function test() local x = 1 end
    PUC:  linedefined 1  lastlinedefined 1
    was:  linedefined 0  lastlinedefined 0
    now:  linedefined 1  lastlinedefined 1

`bc_proto` gained `defline`/`endline`, filled in `addkid` from the N_FUNC node and copied at CLOSURE.
db.lua moved from :44 (this defect) to :91. Suite 25/25 both executors.

## Two measured divergences found while chasing db.lua (not fixed)

1. **A file chunk's error message still shows `[string "file"]`.** PUC's standalone prefixes the source name
   with `@`, so an error reads `probes/zz_bg.lua:10: attempt to perform bitwise operation on a string value`,
   ours reads `[string "probes/zz_bg.lua"]:10: ...`. `wb_lv_run` does keep the `@` marker (the branch is
   right), and `wb_lv_format_err` strips a marker when it sees one, so the wrapping happens on a third path
   that still has to be located. Visible to any user program that prints an error.

2. **A failed assert inside a bytecode frame reports an unrelated line.** bitwise.lua fails at a check near
   :212 but the message says `bitwise.lua:176` (a `return a & 0xFFFFFFFF` in a completely different
   function). The value must be reported from the frame that raised, not a stale `curline`.

## How to find the true failing line when the line is wrong

Wrap `assert` in a copy of the file so the failure reports itself:

    local _realassert = assert
    function assert (v, m)
      if not v then error("FAIL@"..tostring(debug.getinfo(2,"l").currentline), 2) end
      return v
    end

That turned `bitwise.lua:176` into `:212` -- `assert(bit32.band() == bit32.bnot(0))`. Replacing that assert
with a print showed the VALUES are correct (`band 4294967295`, `bnot 4294967295`, `eq true`), so the failure
is a later check in the same block, still hidden behind the stale-line bug. Replicating the file's own
`bit.band` / `bit.band(...)` / `{...}` shapes in isolation is bytecode-identical to PUC, so the trigger is
specific to that file's execution order.

## calls.lua crashes only when the funcstat patch is applied

With `docs/patches/funcstat-base-resolution.patch` applied, calls.lua exits `0xC0000005` right after printing
`+` (its first section marker). Both of those (and `bitwise`) run on the AST today because their chunks are
refused; the patch is what lets them reach the VM. It stays unapplied until the crash is understood.

## 390: the CHUNK's frame was never line-tracked

`getinfo(2,"l")` from a function the main chunk called reported the chunk's FIRST line for the whole run, so
a failing assert named a line forty lines away (bitwise.lua said :176 for a check near :240). Thirteen lines
reproduce it:

    local function chk(v) print(debug.getinfo(2,"l").currentline, v) return v end
    chk(1)                                   -- PUC 2, was 1
    local t = {}; t.x = 3; chk(4)            -- PUC 6, was 1
    for i = 1, 2 do chk(5) end               -- PUC 7, was 1
    do chk(6) end                            -- PUC 8, was 1
    local function f() return chk(8) end; f()-- PUC 12, was 11
    chk(9)                                   -- PUC 13, was 1

Cause: `bc_run_body` sets `vslot = -1` when `L->bc_root_noframe` (the chunk's frame already exists), and the
dispatch only refreshes `flines[vslot]` when `vslot >= 0` -- so the chunk's recorded line stayed at its
first instruction forever. Pointing `vslot` at the frame that is already there fixes it: the probe above now
matches PUC on eight of nine lines (the ninth, `f()`'s own line, still reports the defline 11 instead of the
call line 12).

Consequence for diagnosis: with correct lines, wrapping `assert` in a copy of bitwise.lua reports
`FAIL@240` -- `assert(bit32.lrotate(0xaaaaaaaa, 2) == 0xaaaaaaaa)` -- instead of the meaningless :176. That is
the real remaining bitwise failure, and it is in `bit32.lrotate` for that specific value.

Also added: `WUA_BCDUMP` prints each instruction's source line (`[L16]`), which is what proved the compiled
line table was correct all along and the frame bookkeeping was not.

Suite 25/25 both executors; benchmarks unchanged.

## 391: in-place arithmetic must not read what it overwrites (bitwise.lua)

`y = (y * 2) + y` returned **12** where PUC returns **9**: the left operand was compiled into y's own
register (the in-place win from item 386) and the right operand then read the NEW y. Two gates now:

* `dest_alias_risk(s, r, rhs)` -- skip dest propagation when the right operand mentions a local stored in the
  destination register.
* `inplace_ok_for_local(s, v, name)` -- `x = <value>` may write x's own register only when the value reads x
  at most as its leftmost operand: `x = x + 1` stays one ADD, `x = (x*2) + x` takes a temp.

    x = 0xaaaaaaaa; b = 2; a = (a<<b) | (a>>(32-b))     PUC/inplace identical now
    y = (y*2) + y -> 9     z = z + (z*3) -> 8           both were wrong before

This was the real bitwise.lua failure (`bit32.lrotate(0xaaaaaaaa, 2)`), not a bit32 bug at all: with the
funcstat patch applied too, **bitwise.lua now prints OK and exits 0 on the VM**, where it previously refused
the chunk entirely. Suite 25/25 both executors; benchmarks unchanged.

## calls.lua 0xC0000005 is inside `fat`, only with the funcstat patch

Bisected by line: `head -83` is clean, `head -84` crashes, and the crash sits on

    function fat(x) if x <= 1 then return 1 else return x*load("return fat(" .. x-1 .. ")", "")() end end
    assert(load "load 'assert(fat(6)==720)' () ")()

with `WUA_BCDBG` printing `ENTER fat nargs=1` as the last line -- so the fault is in that function's frame, not
in the funcstat statements themselves. A minimal chunk with `function a.b.c.f1`, `function a.b.c:f2`, `fat` and
the nested `load` calls runs correctly, so the trigger is context-dependent: some register/upvalue state of the
1439-instruction chunk that a 20-line probe does not reproduce. `docs/patches/funcstat-base-resolution.patch`
carries the fix (globals resolved through the normal name path, locals unchanged) and now also passes
bitwise.lua; it stays unapplied until this is understood.

## 392: a VM closure carries parameter NAMES (the AST path binds them)

gdb put calls.lua's 0xC0000005 exactly:

    #0 call_lua_results_impl (fn=0x1d0448, nargs=1) at wb_lv_eval.c:1953
       1953  env_ord_add (L, e, fn->params[i]);
    #3 wb_lv_call_value -> #4 bc_run_body -> #6 call_lua_results_inner (nargs=1)
    #9 wb_lv_eval_multi ...

`L_CLOSURE` set `fn->nparams` but never `fn->params`, and the AST's binding loop walks
`fn->params[i]` for `i < nparams`. So the moment a VM closure is entered through the evaluator -- which happens
when a chunk the VM bailed on is re-run on the AST -- it dereferences NULL. `L_CLOSURE` now fills `params`
from the proto's `rname[0..nparams-1]`.

Measured: the segfault becomes a clean `calls.lua:80: attempt to perform arithmetic on a nil value`, i.e. the
closure is now entered with its parameters bound... except that this particular call arrives with
`nargs == 0` (gdb: `call_lua_results_inner (fn=0x52729a8, nargs=0)`), so `x` is nil and `x-1` fails. The
remaining defect is the AST fallback passing the wrong argument count, not the parameter names.

Suite 25/25 both executors with this fix alone; the funcstat patch on top gives 24/25 (calls.lua now fails
loudly instead of crashing, bitwise.lua passes).

## calls.lua's remaining failure, traced (funcstat patch + params fix)

Under gdb with the patch applied the chain is now:

    #0 call_lua_results_impl (fn=0x52829f8, nargs=0)     <- AST binding loop, params ok now
    #2 wb_lv_call_lua_results  (nargs=0)
    #3 wb_lv_call_value        (nargs=0)
    #4 bc_run_body (p=0x1d2098, nargs=1)                 <- a VM frame
    #5 wb_lv_bc_run (p=0x1d2098, nargs=1)
    #6 call_lua_results_inner  (fn=0x527c4a8, nargs=1)
    #8 wb_lv_call_value        (nargs=1)
    #9 wb_lv_eval_multi (e->t = N_CALL, e->line = 1)     <- `return fat(5)`, the loaded chunk

So: an AST chunk (`return fat(x-1)`, a one-line chunk from `load`) calls a function with ONE argument, that
call enters a VM frame correctly, and inside that VM frame a call goes out with **zero** arguments to a
function whose body then fails at `calls.lua:80` (`x*load(...)()`) because `x` is nil. The VM frame is `fat`
and the zero-argument call is its `load(...)()` tail -- which is correct in the source, so the mismatch is
either the register window of that `CALLVAR`/`CALLALL` pair or which closure the AST picks up for `fat`
(a VM closure and an AST closure can coexist once the chunk has been re-run on the evaluator).

Next: print `p->nparams`, the callee value's type/bc and `a`/`nfixed` for that CALLVAR inside bc_run_body.

## Tried: compile `load`ed chunks on first call -- 9 files red, reverted

Mixing executors inside one call chain is where the calls.lua argument-count failure lives, so the obvious
fix is to stop mixing: when `call_lua_results_inner` sees an AST function with a body and no proto, compile it
once and run it on the VM (the same lazy path `N_FUNC` closures already use). Measured, suite on the VM:

    before:  25/25
    after:   16/25   (locals, math, nextvar, events, literals, calls, errors, coroutine, files red)

A `load`ed chunk is not shaped like a nested `N_FUNC`: it has no `params`, its `src`/chunkname is the caller's,
and a mid-function bail leaves `bc_unsupported` set for code that expected the evaluator. Reverted; the AST
stays the executor for `load`ed chunks until the chunk-proto path is made to carry its own source name.

## 393: error messages kept the '[string "..."]' wrapper for named chunks

Every error raised inside a chunk loaded as `load(src, "@name")` -- and inside any file the interpreter runs,
which is a `@name` chunk -- was printed as

    [string "mychunk.lua"]:1: attempt to perform arithmetic on a nil value

where PUC prints `mychunk.lua:1: ...`. `wb_lv_format_err` stripped the `@` marker from the name and THEN asked
the shortener to shorten it; the shortener decides between `file.lua` and `[string "..."]` from the marker it
no longer had, so it wrapped a plain file name in the raw-chunk form. It now shortens from the marked
spelling.

Measured, both executors, against the reference:

    load("local a = nil + 1", "@mychunk.lua")   PUC mychunk.lua:1: ...   now identical (was [string "mychunk.lua"])
    running probes/zz_bg.lua as a file          PUC probes/zz_bg.lua:10: ...   now identical

`debug.getinfo(1,"S").source`/`short_src` were already right, which is what made this look like two different
bugs. Suite 25/25 both executors; benchmarks unchanged.

## 394: `return f()` with a BYTECODE callee returned NOTHING (calls.lua now passes)

Ten lines reproduce it:

    function vmf() return 30 end
    local c = load("return vmf()", "")
    print("a", c())        -- PUC 30, ours printed "a" with no value

`return f()` is a proper tail call, and `call_lua_results_impl`'s loop adopted the callee as `fn = tfn.as.fn`
and ran it as an AST function. A bytecode closure has NO AST body (`fn->body == NULL`), so nothing ran and the
frame returned zero values -- which is also why `x * load(...)()` inside calls.lua's `fat` saw nil. The loop now
runs a bytecode tail callee on the VM and hands its results back verbatim, like the C-function tail case.

With this and the funcstat base-resolution fix (globals resolved through the normal name path instead of the
`i < 0` test that a fresh N_NAME always fails):

    calls.lua   FAILED (0xC0000005 -> wrong arity -> OK)      now passes on the VM
    bitwise.lua refused the chunk -> assertion -> OK          now passes on the VM

Suite 25/25 on BOTH executors with both changes; benchmarks unchanged (binarytrees 0.33 vs PUC 0.30,
fannkuchredux 0.57, spectralnorm 0.65, nbody 0.12). db.lua advances from a refused chunk to :91, which needs
`getinfo(2).name`/`namewhat` for a call the VM makes (`a.name == 'f' and a.namewhat == 'local'`).

## 395: a VM frame is named by its CALL SITE (getinfo(2).name / namewhat)

PUC's `name`/`namewhat` describe how a function was CALLED, and the VM only knew the
closure's own name. `GETLOCAL` now publishes the local's name ("local") the way `GETFIELDK` already published
a field's, and the frame push records `fnames[vslot]`/`fwhats[vslot]` from it:

    local g = {x = function() print(debug.getinfo(2).name, debug.getinfo(2).namewhat) ... end}
    local f = function() return g.x() end ; f()
    PUC: f  local      ->  ours: f  local   (identical, both levels)

Measured identical to the reference for level 1 (`x`/`field`) and level 2 (`f`/`local`). Suite 25/25 both
executors; benchmarks unchanged.

Two things stay open for db.lua:

* its failure is reported as `:91` with an EMPTY chunk name -- the same class of misattribution that hid
  `:46` behind `:176` earlier, so the number cannot be taken at face value; an `assert` wrapper in a copy of
  the file is the way to the true line (docs item 390 has the snippet);
* `activelines` for a compiled function must satisfy PUC's four boundary probes (linedefined+1 and
  lastlinedefined active, linedefined and lastlinedefined+1 not). Walking the AST gives different lines, so a
  compiled closure keeps `activelines = NULL` and `getinfo("L")` reports the defline..endline range, which
  passes exactly those probes.

## db.lua depends on HOW it is run -- and that is the fastest way to see where it stands

Loading the same file two ways gives two different first failures, which is itself the measurement:

    wua db.lua                 (main chunk, COMPILED by the VM)   :91, with 0 frames and an EMPTY chunk name
    dofile("db.lua") via a wrapper (load()ed chunk, AST)          :411, both executors

The AST path reaching :411 is real progress -- that is the temporary-slot test that needs
`debug.getlocal(2,3)` to see the in-flight `(a+1)`, i.e. the string of debug fixes in items 387-395.

The compiled path stopping at `:91` with **zero frames recorded and an empty chunk name** is a
VM-specific hole: an error raised with nframes == 0 and L->chunkname == "" cannot be attributed, and
db.lua builds exactly such a state itself (`dostring(a, "")` at :72 loads a chunk with the empty name, whose
body defines the global `f` that :101 onwards exercises). Until a raise from that context reports the frame
that raised, the number 91 cannot be trusted either.

### Instrumentation trap (cost two dead ends)

db.lua asserts its OWN line numbers (`testline = 19`, `b.lastlinedefined == b.linedefined + 10`,
`db5.lua:3` in the reference run). Inserting a single `print` into a copy SHIFTS those numbers and makes the
file fail on the insertion, under PUC as well as under us. Instrument it by loading it from a wrapper
(`dofile`) so its own text is untouched, or by overriding `assert` in the wrapper -- appending the override at
the TOP of a copy invalidates every line-number assertion in the file.

## 396: after a chunk named "" every error loses its position (partly fixed)

Reproduced in five lines, VM only:

    local function d(s,x) return load(s,x)() end
    d("x=1", "")
    pcall(function() error("boom") end)   -- PUC: probes/zz_tail.lua:3: boom   ours: boom

The reference keeps the file name; we lose it for the REST OF THE RUN, which is exactly why db.lua's failures
printed as `:91:` with no file. Two hygiene fixes landed (suite 25/25 both executors):

* `wb_lv_call_value` now saves and restores `L->chunkname`/`L->curline` around `call_lua_results_impl`, the
  path the VM takes; `call_lua_results_impl` names a chunk's frames with the chunk's own source and never put
  it back, and `load(src, "")` supplies the empty name;
* `wb_lv_error` falls back to the running frame's source (then `cur_fn->src`) when `L->chunkname` is empty.

BUT the poison SURVIVES both, and the diagnostic says why: with `WUA_ERRDBG` armed, `wb_lv_error` is **never
called** for `error("boom")` or for a failed `assert` -- those take a different raise path, which formats the
message itself and has the same empty-name problem. That path is where the next fix goes: find what
`error`/`assert` call (not `wb_lv_error`), and give it the same source fallback.

## 397: `error`/`assert` use `raise_at_level`, and it dropped the position too (fixed)

The raise path for `error()` and a failed `assert` is `raise_at_level` in the host layer, not `wb_lv_error` --
which is why arming WUA_ERRDBG showed nothing. It built the prefix from `L->fchunks[idx]` (or the global chunk
name) and only prefixed when that name was non-empty; after a chunk named "" had run, every later message was
bare, exactly like item 396's `wb_lv_error` case. It now derives the source from the frame's own function
(`L->frames[idx]->src`) and then `cur_fn->src`:

    d("x=1", ""); pcall(function() error("boom") end)
    PUC: probes/zz_tail.lua:3: boom        ours: probes/zz_tail.lua:3: boom   (was bare "boom")

Suite 25/25 both executors; benchmarks unchanged.

## The remaining db.lua failure is FRAME NAMING, and the mechanism is now obvious

With WUA_TRACE the failing frames print:

    ERROR [value] at @db.lua:91
      [2] C name:0
      [1] Lua x:91
      [0] Lua =chunk:97

For `assert(f() == 'xixi')` the VM emits GETGLOBAL assert, GETLOCAL f, CALL f, CALL assert. `pending_name` is a
SINGLE global pair, so by the time `f`'s frame is pushed the pair holds whatever the LAST name-load set -- in
db.lua's case a name from the argument evaluation, not `f`. PUC does not have this problem because the name is
debug info ON THE CALL INSTRUCTION (which register held the callee), not a global.

The fix is to record name/namewhat per CALL instruction at COMPILE time (the compiler still has the callee
expression) and read it in the CALL handlers; `pending_*` stays as the fallback for the AST path.

## 398: the callee's name lives ON THE CALL INSTRUCTION

`pending_name` was a single global pair, so a frame was named by whichever name-load ran last: with
`assert(f() == 'xixi')` the VM emits GETGLOBAL assert, GETLOCAL f, CALL f, CALL assert, and the frame for `f`
got the argument helper's name. PUC does not have this problem because the name is debug info on the call
instruction.

The compiler now records {pc, name, namewhat} for every CALL/CALLVAR/CALLALL whose callee is a name, a field or
a method (`note_call`), and `wb_lv_bc_compile` materialises `bc_proto.cname/cwhat` indexed by pc. The CALL
handlers read them before invoking; `pending_*` stays as the fallback for operands loaded earlier.

Measured with WUA_TRACE on db.lua -- the frame names are now right where they were nonsense:

    before:  [1] Lua checkactivelines:96   [0] Lua =chunk:97
    after:   [1] Lua f:96                  [0] Lua =chunk:97

Suite 25/25 on both executors; benchmarks unchanged (binarytrees 0.38 vs PUC 0.25, fannkuchredux 0.58,
nbody 0.12).

db.lua:91 still fails, and the reason is now a different one: `getinfo` RE-DERIVES `namewhat` from
`L->cur_env` when the recorded kind is local/global, and `cur_env` is the CALLEE's scope, where the caller's
name is not visible. The recorded `fwhats[ix]` should win; the patch for that is the next step.

## Where db.lua:91 stands (state, not a fix)

`getinfo`'s namewhat block already prefers the recorded frame kind:

    if (ix >= 0 && ix < L->nframes && L->fwhats[ix]) nw = L->fwhats[ix];
    else nw = fn ? "local" : "";

and with item 398 the frame IS named `f:96` in the WUA_TRACE dump. So the assert at db.lua:91
(`a.name == 'f' and a.namewhat == 'local'` for `getinfo(2)` from inside `g.x`) should hold, yet it still
fails -- which means `nm` (the NAME half) is not coming from the frame. Reading `getinfo` next: the name is
built earlier in the function from `L->pending_name`/`fnames[ix]` and the file is long enough that the wrong
variable is easy to hit.

Next: print `a.name`/`a.namewhat` from inside that exact context. The trick that does NOT shift db.lua's line
numbers is a wrapper that loads it (`dofile`) with `assert` overridden -- but that also changes the executor to
the AST, so the compiled path needs the same trick applied from a C-side env var or a hook instead.

## 399: a CAPTURED local callee was reported as an "upvalue" (db.lua:91 passes)

`note_call` classified the callee with `find_local`, which only sees plain locals -- a captured local lives in a
cell, so `find_local` missed it and the call fell through to `what = "upvalue"`. WUA_GIDBG printed it plainly:

    GIDBG level=2 ix=1 nm=f nw=upvalue fn=?

so db.lua:91's `a.namewhat == 'local'` could never hold. `find_loce` (which covers cells) fixes it. db.lua now
gets PAST :91 and its next failure is a different, deeper one:

    :25: wrong trace!!      (db.lua's `test`, comparing the line-hook events of a traced chunk)

Suite 25/25 both executors; benchmarks unchanged (binarytrees 0.33 vs PUC 0.30, fannkuchredux 0.58).

## db.lua's line-trace test: reproduces clean in isolation, fails inside db.lua

The next failure after :91 is db.lua's `test` -- it arms a line hook, runs `load(s)()`, and compares the event
sequence against an expected list. The first failing case is

    test([[\nlocal function foo()\nend\nfoo()\nA = 1\nA = 2\nA = 3\n]], {2, 3, 2, 4, 5, 6})

The SAME chroma-length and shape reproduced standalone is identical on both executors:

    local function test (s, l) ... debug.sethook(f,"l"); load(s)(); debug.sethook() ... end
    t1 {2,3,2,4,5,6}   t2 {1,3,4,3,4}   t3 {1,2,1,2,1,2,1,3}      PUC == VM == AST

so the sequence OUR hook produces for those chunks is right, and something about db.lua's own state at that
point changes it (globals created by earlier tests, `collectgarbage()` inside test, or the hook being armed
inside a compiled function whose last line we report differently).

Next instrument: a line-event log (WUA_HOOKDBG logs call/return only) that prints (event, line, nframes) from
`fire_line_hook`, then run db.lua and diff the first twenty events against the expected list.

## 400: WUA_LINEDBG, and the first four db.lua trace tests are exact

`fire_line_hook` logs the events it actually fires (`WUA_LINEDBG`: `EVL line=N nf=K`, printed AFTER the
in_hook/lastline guards -- `WUA_HOOKDBG`'s `HC` lines print BEFORE them, so they include the rejected calls the
hook makes on its own body and are not a trace).

Running db.lua with it gives the event stream, and the first four `test()` calls are byte-exact against the
reference:

    test 1  {2,3,4,7}                  ours 2,3,4,7          ok
    test 2  {2,3,2,4,5,6}              ours 2,3,2,4,5,6      ok
    test 3  {2,5,6}                    ours 2,5,6            ok
    test 4  {1,3,4,3,4}                ours 1,3,4,3,4        ok
    test 5  {1,2,3,4,3,4,3,4,3,5}      ours 2,1,...          divergence starts here

Each of those five chunks reproduces EXACTLY in isolation on the VM (`local a`/`a=1`/`while` -> 1,2,3,4,3,4,3,4,3,5
on all three executors), so whatever adds the stray leading `2` before the `1` is context-dependent. Next: run
`WUA_LINEDBG` on db.lua truncated to just the `test` definition plus the fifth call, and compare with the
standalone run of the same chunk -- the difference will be in how the chunk's FIRST instruction is attributed.

## 401: a `break` does not fire the if's `end` line; activelines come from the proto

Two fixes, each measured against the reference, each moving db.lua a long way:

**A `break`/goto leaves no `end` event.** The AST fires the closing `end` line of an `if` after a branch runs
(normal fall-through, which PUC does have an instruction for). When the branch `break`s out, PUC jumps straight
past and has NO instruction there, so no event. Our three `if`-branch fires now require `!L->has_goto`:

    while math.sin(1) do
      if math.sin(1)
      then break
      end
    end
    a=1
    PUC/ours: 1,2,3,6      was: 1,2,3,4,6 (the if's `end` on line 4)

**activelines come from the bytecode's line table.** `getinfo(f,"L").activelines` reported the
defline..endline RANGE, which db.lua:222 rejects outright (`next(activelines) == nil` after removing the
expected lines). A compiled proto has a real per-instruction line table, so the table is built from
`bp->code[i].line` plus the function's `endline` (PUC's final RETURN sits on the `end`):

    db.lua: :222 (checkactivelines) -> :286

Suite 25/25 on both executors; benchmarks unchanged (binarytrees 0.38 vs PUC 0.25, fannkuchredux 0.58,
nbody 0.12).

## 402: the VM's varargs were invisible to debug.getlocal (db.lua :286 -> :314)

`debug.getlocal(level, -1)` reads the frame's vararg list. The AST call path sets `fvas`/`fvan`; the VM copies
its varargs into the reserved top registers (`R[BC_VARBASE + i]`) and left `fvas` pointing at the AST's stale
buffer, so every negative index answered nil:

    -1 nil nil / -2 nil nil / -3 nil nil        (AST and PUC: "(vararg)", x / y / z)

`bc_run_body` now points the frame at the live register slice (`L->fvas[fi] = R + BC_VARBASE`,
`L->fvan[fi] = nva`). Identical to PUC for -1..-4 and for a function called with no extra arguments.

db.lua: :286 -> :314. Suite 25/25 both executors.

:314 is the next wall: inside a line hook, `string.match(debug.traceback(), "\n(.-)\n")` returns nil. The
exact block reproduces faithfully standalone (PUC, VM and AST all print
`\tprobes/zz_hk2.lua:5: in hook '?'`, count 3), so -- as with :25 -- the trigger is upstream state, and the
line-cut bisect that found that one is the tool: cuts 296/300/305 pass, 310+ are mid-block parse errors, so the
next slice must include the whole `do` block (308..~323).

## 403: a chunk-level BAIL re-runs the chunk -- duplicate side effects (found via db.lua:314)

db.lua:314 reproduces with a 24-line slice (db.lua 282-305 + the `do` block 308-323) and ONLY under
`WUA_VM=1`; the trigger is the 1000-argument call `foo(table.unpack(a))` (nva 1000 > BC_VARMAX 32). Minimised:

    local function foo (...) local t = table.pack(...) return t.n end
    local function tb () return (debug.traceback():gsub("\n.*","")) end
    print("small", foo(1,2,3), tb())
    ...
    VM prints `small ... stack traceback:` TWICE.

The second copy is the one that matters: the CHUNK bailed, and `wb_lv_eval.c` re-runs the WHOLE chunk on the AST
-- including every print that already happened. PUC has no such fallback, so this is a conformance bug in its
own right, independent of the debug library, and it makes any mid-run bail in a side-effecting chunk observable.

Also measured: after a >BC_VARMAX call, `debug.traceback()` at top level returns bare `stack traceback:` -- the
frame stack is empty where PUC lists the main chunk. So the bail path loses the frame stack even though the
values are right.

Fixed here (kept, does not fix :314): the `nva > BC_VARMAX` bail returned from `bc_run_body` AFTER pushing its
call frame and registering its GC root, leaving a phantom frame and a dangling root. It now unwinds both before
returning.

Next: give the VM a vararg representation that does not need the fixed 32-slot copy (PUC keeps `...` in the
frame and reads it by index), which removes the bail for the common `f(table.unpack(t))` shape entirely.

## 404: the vararg-by-pointer redesign -- works, but crashes at teardown (REVERTED)

Attempted the structural fix from item 403: above BC_VARMAX the varargs live in an ARENA buffer (`vas`) instead
of the reserved registers, `L_VARARG`/`L_VARARGS` read `vas`, and `L_CALLVAR` assembles the argument list in an
arena buffer when it does not fit the window (`var_in_regs` tracks whether the preceding VARARGS copied them).

Measured result: the CORRECT output, and the duplicate-execution symptom is gone --

    PUC:  small 3 / 40 40 / 1000 1000
    ours: small 3 / 40 40 / 1000 1000        (was: the first line printed twice, then a bail)

but the O1 binary exits with 0xC0000005 after the last print, and the SAME binary under gdb prints all three
lines and exits normally. A layout-dependent crash at teardown, not a wrong answer.

Reverted in full (`git checkout -- src/wb_lv_bc.c`); suite 25/25 both executors on the reverted tree. A crash is
worse than the bail it replaces, and this must not be left in the tree half-diagnosed.

Next attempt should resolve the teardown crash FIRST: the arena copy is not in the VM root set for the rest of
the frame's life, so a collection between the bail point and the call can move/free what `vas` points at -- that
is the prime suspect, and it explains why an allocator layout that happens to defer collection (gdb) hides it.

## 405: the 1000-argument crash is a REGISTER-WINDOW OVERRUN in CALLVAR (exact site)

Second attempt at the vararg redesign, instrumented this time. Trace of
`foo(table.unpack(b))` with 1000 elements (`zz_tb2.lua`):

    DBG callvm a=5 n2=40  regs=1        <- 40 args: OK, callee entered with nargs=40
    DBG big ok nva=40
    DBG body n=11
                                       <- crash, NO "enter ... nargs=1000"

So the fault is in the CHUNK's own CALLVAR, before the callee is entered, and the mechanism is now pinned:
`argv = &R[a + 1]` with `n2 = 1000` feeds the call a pointer into a 256-register window that ends at
BC_VARBASE (224). Reading R[a+1 .. a+1001] is an out-of-bounds read of the VM's stack array -- 0xC0000005,
deterministic standalone, and invisible under gdb because the layout happens to place the stack in mapped memory.

The values are not there anyway: `table.unpack` returns them as ONE MULTI in R[a] (`last_multi`), so the tail has
to be assembled from `R[a].as.multi->v`. The attempted fix built exactly that buffer and still crashed, so a
second factor remains -- most likely `last_multi` being set while `R[a]` no longer holds the MULTI by the time
CALLVAR runs (an intervening GETFIELD/name load reuses R[a]).

Reverted again; suite 25/25 both executors on the clean tree. Third attempt should start from the disassembly
(`WUA_BCDUMP`) of `foo(table.unpack(b))` and confirm what R[a] holds at the CALLVAR, rather than assuming.

## 406: varargs beyond the register window -- FIXED (db.lua :314 -> :356, suite 25/25)

Third attempt, and the disassembly answered the question the first two skipped. For
`print(foo(table.unpack(b)))` the chunk compiles to

    16 GETFIELDK  a=4 (table.unpack)
    17 GETLOCAL   a=5 (b)
    18 CALLALL    a=4 b=1        <- results become ONE MULTI, written to R4
    19 CALLVAR    a=3 b=0 c=2    <- foo, 0 fixed args, tail = last_n = 1000
    20 CALLVAR    a=2 b=0 c=1    <- print

so the argument tail begins where the CALLALL PUT it -- `R[a+1+nfixed]`, which is the MULTI's own slot. My
earlier attempts looked for the MULTI in R[a] (the CALLEE's register) and, not finding it, fell through to
`R[a+1+nfixed+i]`, a 1000-element read past the end of the 256-register window: 0xC0000005, deterministic
standalone, invisible under gdb (layout).

Three changes, all measured:

1. **Above BC_VARMAX the varargs live in a rooted arena copy** (`vas`, registered in `L->vmroots`) instead of
   bailing. `L_VARARG`/`L_VARARGS` read `vas`; a bail used to re-run the WHOLE CHUNK on the AST and repeat
   every side effect (item 403).
2. **CALLVAR assembles a contiguous argument list** when `n2 > BC_VARBASE - a`, taking the tail from the MULTI
   at `R[a+1+nfixed]` when that is one, else from the window, else from `vas`. The count follows the opcode's
   own rule: c=1/2 pass `last_n`, c=0/7 pass `va_n`.
3. **SETLIST reads the MULTI too**: `{unpack(a)}` with 2000 elements crashed for the same reason (sort.lua).

    db.lua: :314 -> :356
    suite:   25/25 AST, 25/25 VM (sort.lua included)
    benchmarks unchanged: binarytrees 0.33 vs PUC 0.30, fannkuchredux 0.58, nbody 0.12

:356 is a different feature (debug line/name info), not this path.

## 407: VM local slots are ACTIVE locals, not register indices (db.lua :356 -> :360)

`debug.getlocal(level, i)` in a compiled frame indexed `rname[i-1]` directly -- register-addressed. But a finished
block leaves a hole (`do local a,b,c end` then `local feijao`), and PUC numbers the locals ACTIVE at the pc,
contiguously. Measured on db.lua's `g`:

    PUC:  1 arg | 2 feijao | 3 AAAA | 4 B | 5 nil
    was:  1 arg | 2 nil    | 3 feijao | 4 AAAA | 5 B | 6 (temporary)
    now:  1 arg | 2 feijao | 3 AAAA | 4 B | 5 nil

so `debug.setlocal(2,3,"pera")` returned "feijao" and wrote the wrong register; db.lua:356 wants "AAAA". The
lookup now walks `rname` skipping holes and takes the idx-th ACTIVE name, returning its register for the write.

db.lua: :356 -> :360. Suite 25/25 both executors; benchmarks unchanged (binarytrees 0.39 vs PUC 0.25,
fannkuchredux 0.59).

:360 is `string.find(getinfo(2).source, "^@.*db%.lua$")` for the calling function `g`.

## 408: `nups` is the closure's count (PUC ldebug.c), and `_ENV` is why db.lua:360 still fails

Read from the reference sources rather than guessed: PUC's `ldebug.c` computes the 'u' group as

    case 'u': ar->nups = (f == NULL) ? 0 : f->c.nupvalues;
              if (!LuaClosure(f)) { ar->isvararg = 1; ar->nparams = 0; }
              else { ar->isvararg = f->l.p->is_vararg; ar->nparams = f->l.p->numparams; }

i.e. the CLOSURE's upvalue count, not the proto's `sizeupvalues` -- and that is true in 5.1, 5.3 and 5.4 alike
(checked against lua.org/source for all three). Two things followed:

* A compiled closure kept its captures in `upvals`/`updesc` while `fn->nup` stayed 0, so `getinfo(2,"u").nups`
  was 0 for a function with captures. `L_CLOSURE` now sets `fn->nup = kid->nup` beside `fn->nupvals`, which is
  safe because the collector deliberately does NOT walk a closure's upvalue array (it reaches boxes through the
  open scopes) -- verified in `gcmark`.
* `isvararg` was hardcoded TRUE for Lua closures. It now reports the proto's flag (and stays 1 for a C closure,
  as PUC does).

Measured, `local function touches_global() return print end`:

    PUC:  nups 1, getupvalue(f,1) -> "_ENV"
    ours: nups 0, getupvalue(f,1) -> nil
    pure function (no globals): both 0

so what is still missing at db.lua:360 is **`_ENV` as a first-class upvalue**. We resolve globals directly and
never materialise it. PUC gives EVERY function that touches a global exactly one upvalue named `_ENV`, which is
also what makes `local _ENV = ...` rebinding and `getupvalue`'s names work. Making that real is the fix; adding 1
to the count without exposing the upvalue would pass db.lua:360 and break the getupvalue tests after it.

Suite 25/25 both executors with these two changes.

## 409: _ENV groundwork -- the closure owns its environment, the cache validates the table

First half of making `_ENV` a real upvalue (item 408). Behaviour-neutral on its own; the suite and every
benchmark are unchanged, which is the point of landing it separately.

* `wb_lv_func` gained `envt` (NULL = the globals table). `L_CLOSURE` inherits it from the creating closure, so
  a nested function sees its parent's environment; the chunk's stays NULL/globals.
* VM `GETGLOBAL`/`SETGLOBAL` resolve through `cur_fn->envt` when set. `local _ENV = t` will therefore change
  what a closure's globals mean, rather than being cosmetic.
* The inline cache for globals now validates `cache->tab == envt` as well as the version. Two closures can share
  one proto with different environments, so a version-only check would hand one of them the other's value.
* `bc_proto` gained `has_env`, for the compiler to set when it emits a global access.

Still to do, in order: set `has_env` at the global-access emit sites; give `bc_proto` the upvalue NAMES
(`collect_nested` has the (instack, index) plan in `cs.ups` but not the names, so it must record them);
then `getinfo` can report `nup + has_env` and `getupvalue`/`setupvalue` can expose `_ENV` at that index -- with
`getupvalue` also needing a bytecode branch, since it currently indexes `fn->upname`, which a compiled closure
does not have (nup was 0 before, so the out-of-range check hid it; now that `nup` is real for VM closures that
is a NULL deref waiting to happen and must be fixed together).

## 410: `_ENV` is a real upvalue now (db.lua :360 -> :398)

Finished what item 409 started. In PUC every function that names a global has exactly one upvalue called
`_ENV`; ours resolved globals directly and materialised nothing.

* `emit()` records `has_env` for any proto that emits GET/SETGLOBAL (one place, because there are five emit
  sites -- putting it at the call sites is how the previous attempt broke a brace).
* `resolve_upval` already received the variable's NAME, so it now records it in `bcst.upn[]` and `addkid`
  copies the list onto the proto (`bc_proto.upname`). Upvalue names for bytecode closures no longer have to
  be invented.
* `getinfo("u").nups` = `nup + has_env`.
* `getupvalue`/`setupvalue` grew a BYTECODE branch: indices 1..nup address the closure's real cells through
  `fn->upvals`, and index `nup+1` is `_ENV`. `setupvalue` on it rebinds `fn->envt`, which is why the VM's
  global lookups honour it. This branch also removes the NULL-deref that item 409 left behind (`getupvalue`
  indexed `fn->upname`, which a compiled closure does not have).

Measured against the reference, all three executors identical:

    touches_global: nups 1, getupvalue(f,1) -> ("_ENV", table)
    pure function:  nups 0
    setupvalue(f,1,{x=99}) returns "_ENV" and the closure reads x from the new table

db.lua: :360 -> :398. Suite 25/25 both executors; benchmarks unchanged (binarytrees 0.33 vs PUC 0.29,
fannkuchredux 0.59).

## 411: the VM fires call/return hooks (db.lua :398 -> :429)

`debug.sethook(f, "c")` produced ONE call event where the reference produces three: the VM's fast path calls
`wb_lv_bc_run` directly, so a Lua->Lua call never reached `wb_lv_call_value`, which is the only place that
fires them. Probe, `outer()` calling `inner()`:

    PUC: 3 events (outer, inner, one C)
    was: 1 event  (the C one only)      -> db.lua:398 saw neither f nor g called
    now: 3 events                        -> identical

`wb_lv_fire_call_hook` (in wb_lv_eval.c, beside the line-hook wrapper) fires bit 1 before and bit 2 after the
call, and sets `hooking_fn` so `getinfo(2,"f")` names the callee while the hook runs -- the same protocol
`wb_lv_call_value` already used. All four direct `wb_lv_bc_run` sites in the dispatch are wrapped.

One bug this exposed, and it was mine: calling the hook is itself a call, and it overwrote the pending
name/kind the enclosing call site had just recorded -- which is what names the frame about to be pushed. db.lua
regressed from :398 to :360 (getinfo(2).name became 'f' where it must be 'g'). Saving and restoring
`pending_name`/`pending_what` around the hook fixed it and moved db.lua past that assert to :429.

Still open, found by the probe and NOT caused here: inside `local function g() f() end`, `getinfo(1)` reports
name "g" where PUC reports "f" (level 1 is named after its CALLER). Levels 2 and up are right, so the frame
stack itself is fine; it is the name assigned to the innermost frame.

db.lua: :398 -> :429. Suite 25/25 both executors; benchmarks unchanged (binarytrees 0.33 vs PUC 0.25,
fannkuchredux 0.59).

## 412: setuservalue answers nil for a real userdata (db.lua :429 -> :446)

Read from PUC's ldblib.c rather than assumed:

    static int db_setuservalue (lua_State *L) {
      int n = (int)luaL_optinteger(L, 3, 1);
      luaL_checktype(L, 1, LUA_TUSERDATA);
      luaL_checkany(L, 2);
      lua_settop(L, 2);
      if (!lua_setiuservalue(L, 1, n)) luaL_pushfail(L);
      return 1;
    }

so: refuse a non-userdata (light userdata included), require argument 2, and REPORT FAILURE with nil when there
is no such slot. A file handle has zero uservalue slots, so every index fails -- which is exactly what
`assert(not debug.setuservalue(io.stdin, 10))` (db.lua:429) tests. Ours raised unconditionally, a different
answer for a value that IS a userdata (our file handles are tables flagged `is_userdata`, and `type()` already
reported "userdata" correctly).

Probe now identical to the reference on all five calls (type, 2-arg set, index 10, index 2, pair return).

db.lua: :429 -> :446. Suite 25/25 both executors.

## 413: CALLALL passes ONE argument instead of the expanded list (db.lua:446) -- NOT fixed

`{f(table.unpack(a, 1, 30))}` stores 2 values where the reference stores 31. Disassembly of the chunk:

    20 CALL     a=4 b=3 c=0     table.unpack(a,1,30)   (C==0: "all results")
    21 CALLALL  a=3 b=1         f(...)                 (B=1: the FIXED argument count)

CALLALL runs with `cn = n = 1`, so f receives ONE argument; f returns (3, that one) = 2 values. The expanded
results are supposed to be counted by `last_n`, which the preceding CALL sets -- except `L_CALL` never sets it.

Two things were tried and both were REVERTED:

* CALLALL using `last_n` / a MULTI at R[a+1]. Correct for this case but does nothing while `last_n` is 0.
* `L_CALL` recording `last_n`/`last_multi` when C==0. That is the missing half, but C==0 is OVERLOADED in this
  compiler: it means "all results" for an expanding consumer AND is what a statement call emits. Wrapping every
  C==0 result in a MULTI broke `not debug.gethook()` (db.lua:16, a MULTI is always truthy) and, with a
  next-instruction look-ahead added, `load(s,x)()` (db.lua:63, "attempt to call a multi value").

So the real fix is in the COMPILER: emit C=1 wherever a call's result is used as a single value and keep C=0
only for the expansion contexts it already recognises. Then `L_CALL` can record `last_n` unconditionally for
C==0 and CALLALL can use it.

Tree is back at 582e0c0: suite 25/25 both executors, db.lua at :446.

## 414: what PUC actually does with a call's result count (read, then measured)

`lparser.c` uses MULTRET in exactly four places, and `luaK_setoneret` everywhere else:

    489  adjust_assign    luaK_setreturns(fs, e, extra)   -- multi-target assignment, explicit count
    882  lastlistfield    luaK_setmultret(cc->v)           -- table constructor's last field
   1037  funcargs         luaK_setmultret(&args)          -- a call's LAST argument
   1823  retstat          luaK_setmultret(&e)             -- return's last expression
   1395  assignment       luaK_setoneret(...)             -- `x = f()` clamps to ONE value

and `luaK_setreturns` writes `C = nresults + 1`, so PUC's "all results" is C==0 and one result is C==2.

That says precisely where our `C==0` should be allowed, and it is NOT "everywhere expr() compiles a call".

Implementation attempted, and REVERTED again: `need_expand(p, pc, a)` decides from the NEXT instruction and the
register it reads -- CALLALL/CALLVAR take arguments from A+1 with B fixed ones (`a == na + 1 && nb >= 1`),
SETLIST reads B, RETVAR reads A -- while `L_CALL` keeps a MULTI + `last_n` only in those spots, and CALLALL
assembles the list from it. That combination made the probes exact:

    {f(table.unpack(a,1,30))}   -> 31 values (was 2)
    {g()}                        -> 31          `not debug.gethook()` -> fine
    suite                        25/25 both executors

but db.lua regressed to an UNNAMED "assertion failed!" (an assert inside a load()ed chunk) and its stdout
showed '+' BEFORE the banner -- the duplicate-execution signature of a chunk-level bail, so something in the new
path sets `bc_unsupported`. Adding a `last_n/last_multi` reset at the start of L_CALL did not change it.

Also learned, and worth keeping: the first version of `need_expand` used `na == a + 1`, which never matched --
the callee sits in A and the arguments from A+1, so the relation is `a == na + 1`. Getting that wrong made t3
come out as 4 instead of 31, a size that looks like progress and is not.

Next: find what bails. `WUA_BCDBG` prints "BAIL at ..." with the pc, so run db.lua with it and read the last one.

## 419: the table-constructor fix WORKS for :446 and breaks a CLOSURE capture

The right place to fix `{f(table.unpack(a,1,30))}` is the constructor's expanding field: it compiled its
arguments one-by-one with `expr()`, which gave the inner call C==0 as a plain CALL, so nothing ever published the
expanded count. Routing them through `compile_args_at` -- the same path a normal call's argument list uses, and
the same rule PUC applies in both `funcargs` and `lastlistfield` -- makes the codegen

    CALLVAR src, na, 2      (inner call expands, results published)
    SETLIST r, src, 0, pos+1

and the probe becomes exact:

    {table.unpack(a)}       -> 100      {table.unpack(a,1,3)} -> 3
    {f(table.unpack(a,1,30))} -> 31, [1]=3, [2]=1, [31]=30
    suite                   25/25 AST and VM

but db.lua regressed to an UNNAMED assertion with its banner printed twice (a runtime bail re-running the chunk).
`WUA_BCDBG` names it: 6 BAILs, the first at `pc=21/27 line=473`, which is the hook function defined at db.lua:468
-- `debug.sethook(function (e) ... end)`. pc 22 is a CLOSURE whose upvalue plan says "capture the parent's cell
for `debug`"; `cells[idx]` is NULL there, so `L_CLOSURE` refuses. The baseline has ZERO bails, so the constructor
change shifts something the cell plan depends on: register/slot numbering in the ENCLOSING function, where a
local that must be a box is declared.

Reverted; tree green again (suite 25/25, db.lua :446). Next attempt must keep the constructor's register
discipline identical to the old loop's -- the cell plan is keyed by SLOT, and `compile_args_at` allocates its
arguments from `src+1` while the old code allocated them with `newreg()` in a different order.

## 420: `collectgarbage("count")` is now real allocator usage -- gc.lua passes

Our count was `gc_live_bytes + lstr_bytes + (arena_bytes - at_collect)`, and every term was wrong in a
different way:

| term | what it did | what it should be |
|---|---|---|
| `lstr_bytes` | added on top of arena bytes -- long strings are `arena_alloc`ed (wb_lv_value.c:236), so this counted them TWICE: gc.lua's two 4 MB weak keys read **16513 KB** where the reference reads 8192 |
| `arena_bytes - at_collect` | capacity, not usage. After earlier sweeps the slabs are reused, so 8 MB of new strings fitted existing capacity and the delta was **0** |
| `arena_used - at_collect` | usage, but slab rounding/oversizing lost ~100 KB (read **8094** for 2^13 KB of strings) |

Replaced with an explicit counter, the way PUC tracks `totalbytes`: `L->gc_alloc_since` grows by the exact
aligned size in `wb_lv_arena_alloc`, the sweep zeroes it and recomputes `gc_live_bytes` -- which now also adds
`sizeof(lstrhdr) + len + 1` for every long string that SURVIVES the sweep. Without that last part `count` right
after an explicit `collectgarbage()` reported 1 KB while a 4 MB string was still reachable through a weak table
(gc.lua:465).

    probe (2x 4 MB weak keys)      PUC after a 4096 / after b 8192 / after collect 4096
                                   ours       4160 /           8321 /             4097
    gc.lua                         1 -> 0   (was :194 or :463 assertion failed)
    matrix                         56/57 both executors; only db.lua :446 left

The +1 KB and +64 KB offsets are interned-table and header bytes PUC also carries; the assertions are deltas
with slack, and every one of them now passes.

## 421: the expanding-last-argument constructor path no longer bails -- it exposes db.lua:411 instead

Item 419's fix was retried in the narrow form: keep the OLD per-argument `newreg()` loop for every argument list,
and switch to `compile_args_at` only when the LAST argument is itself a call/`...` (so only those lists change
opcode, not register allocation). That removed the CLOSURE bail entirely -- `WUA_BCDBG` reports ZERO bails where
the broad version reported six, and an instrumented `L_CALLVAR` c=2/c=7 (`WUA_CVDBG`, prints whenever
`n2e > BC_VARBASE - a` or negative) recorded nothing, so the earlier wild-write theory is dead: the bail came
from the broad version disturbing unrelated register allocation, not from a stale `last_n`.

The probe still lands exactly: `{unpack(a)}` 100, `{unpack(a,1,3)}` 3, `{f(unpack(a,1,30))}` 31 with [1]=3 and
[31]=30. But db.lua moves from :446 to **:411** -- on BOTH executors, earlier in the file:

    vm  rc 1  banner printed twice (a bail re-running the chunk)
    ast rc 1  "db.lua:411: assertion failed!"

:411 is in the "manipulating non-registered locals (C and Lua temporaries)" block, which inspects slots through
`debug.getlocal(level, n)`. So a call that now expands into consecutive registers also publishes those registers
as locals, and the slot inventory changes. That is consistent with the one divergence already carried -- the VM's
local slots are shifted by one in the `zz_sl.lua` shape (item 122) -- so :411 and the slot numbering are the same
bug seen from two directions, and the constructor fix is blocked behind it.

Reverted; tree green at ea19199 (56/57 both executors, only db.lua :446). Next: fix the slot publication, then
re-apply this two-line constructor branch unchanged.

## 422: `debug.getlocal` temporaries are bounded by the CALLEE's slot (PUC's luaG_findlocal)

The old rule published a temporary at exactly `last_named_slot + 1`, so a frame with `local x, y` reported
`(temporary)` at slot 3 with whatever stale value sat in that register:

    local function g() local x, y = 1, 2; f(x + 1); end
    debug.getlocal(2, 3)      PUC: nil        ours (before): (temporary) = function: 0x...

PUC bounds it with `limit = ci->next->func.p` -- the CALLEE's slot in that frame -- so temporaries are only the
values BELOW the callee. Implemented as a per-frame `unsigned short ftops[512]`, set to the call's register
index at every `L_CALL`/`L_CALLALL`/`L_CALLVAR`, zeroed when the frame is pushed, and read by `d_getlocal`.

    probe            PUC 1 x=1 2 y=2 3 nil 4 nil 5 nil   ==  ours
    matrix           56/57 both executors, db.lua still :446 (nothing regressed)

This is the slot-inventory divergence carried since item 122, seen from the caller's side. :411 was blocked on it
and now passes, which unblocks the constructor expansion of item 421.

## 423: CORRECTION -- :411 passes on the VM, not on the AST; and the constructor fix still bails

Item 422 reported that db.lua:411 "now passes". That is only true on the VM. Rebuilding with the pre-ftops
binary shows the AST executor failing db.lua at **:411 in every earlier build too** -- it never passed there, and
I had only read the VM's failure line. The AST executor never calls at a register index, so `ftops` is unknown
for its frames; `d_getlocal` now falls back to the slot-after-the-named-locals rule when `limit <= 0`, and the AST
frame push zeroes `ftops` so a stale VM value can never leak into an AST frame.

State, measured:

    VM   db.lua :446      zz_slot2 (x=1 y=2 nil nil nil)  == PUC
    AST  db.lua :411      pre-existing; the AST has no (temporary) publication for the caller

The constructor expansion of item 419/421 was re-applied on top of this: the probe is still exact
(`{f(unpack(a,1,30))}` -> 31) and the suite subset stays green, but the VM run of db.lua ends in an UNNAMED
assertion with the banner printed twice -- a runtime bail that `WUA_BCDBG` no longer names (zero BAIL lines in
that build). So the bail path is real but silent; the next step is to print `L->bc_unsupported` at the L_ERR
label with the pc, not to guess again.

## 424: the bail now names its instruction -- and the constructor bail is an unset UPVALUE

`WUA_BCDBG`'s bail line reported only `pc` and `line`, so three attempts at db.lua:446 were aimed at
instructions I had guessed from a disassembly dump. `L_ERR` now prints the raw opcode byte and all four operands
of the instruction that refused:

    BC: BAIL at pc=21/27 line=473 op=51 a=2 b=0 c=0 bx=1
    BC: BAIL at pc=1458/3336 line=467 op=38 a=21 b=6 c=0 bx=0

op=38 is CALL (the same numbering `WUA_BCDUMP` prints), and op=51 is the third `GETUPVAL`-family entry with an
upvalue index in `bx` -- bx=1. So the constructor expansion does not break a table or a call: the function being
executed at db.lua:473 is reading upvalue 1 of a frame whose upvalue array does not hold it. That is the same
CLOSURE/upvalue-plan family as item 419's `cells[idx] == NULL`, reached through `GETUPVAL` instead of `CLOSURE`,
and it fires only when a table constructor's last argument makes the compiler emit `BC_CALLVAR`.

Reverted to the diagnostic alone; VM db.lua :446, AST :411, suite subset green. Next step is no longer a guess:
instrument `L_CLOSURE` to print each upvalue's `instack`/`idx`/`nupvals` for the proto at line 473 and compare
with the parent's cell table at that point.

## 425: the refusing frame runs with cur_fn = the MAIN chunk (nupvals=0, defline=0)

Instrumented `L_GETUPVAL`'s refusal and ran db.lua under the constructor-expansion build:

    UPDBG idx=1 nupvals=0 nup=1 cur_defline=0 proto_defline=468 cur_hasup=0

The proto being executed is the hook defined at db.lua:468, but `L->cur_fn` is the MAIN chunk: `defline 0`,
`nupvals 0`, `upvals NULL`, while `nup 1`. So the instruction is not wrong -- the frame's identity is. A Lua
function body is running without its own function published as `cur_fn`, and `GETUPVAL 1` (bx=1) therefore looks
up an upvalue the main chunk does not have.

Setting `L->cur_fn = L->hook_fn.as.fn` around `wb_lv_call_value` in `fire_hook` did NOT change it (identical
UPDBG line, identical bails), so the overwrite happens INSIDE `wb_lv_call_value`'s Lua branch -- which is where
to look next: it must set `cur_fn` from the function it is about to run and restore it on the way out, exactly
as the four `wb_lv_bc_run` call sites do.

Reverted. Tree green: 56/57 both executors, VM db.lua :446, AST :411, `{f(unpack(a,1,30))}` still 31 under the
probe when the constructor patch is applied.

## 426: the duplicate banner is the HOOK calling the root chunk

Publishing `cur_fn = fn.as.fn` around `wb_lv_call_lua_results` in `wb_lv_call_value`'s Lua branch (the fix item 425
pointed at) is correct and now in place, and it did NOT clear the bail -- because the hook is entered properly.
Logging the Lua-branch entries under `WUA_BCDBG` shows the real sequence:

    CVLUA defline=468 nupvals=4 save=467     <- the hook at db.lua:468, entered from the chunk (467)
    CVLUA defline=0   nupvals=0 save=468     <- called BY the hook: the ROOT CHUNK function
    UPDBG idx=1 nupvals=0 defline=0 hook=468 inhook=1

So while the hook body runs, it calls a function whose `defline` is 0 and whose `nupvals` is 0 -- the chunk
itself. That single fact explains the symptom that has been visible since the first constructor attempt: db.lua's
banner printed TWICE. The "AST fallback re-ran the chunk" story was wrong; the chunk is being re-entered
recursively from inside the hook, on the VM, and the second entry is what prints the banner and then trips
`GETUPVAL 1` (the chunk has no upvalue 1).

What still has to be found is which call inside the hook resolves to the root chunk closure -- i.e. which value on
the stack that `CALL` reads is the chunk instead of the intended global/local. That is a callee-operand bug, not
an upvalue bug, and the constructor change is what exposes it.

## 427: it is not the root chunk -- it is a chunk built by `load()`, and `cur_fn` survives the error

Chased the ROOTCHUNK log to its source: the call at db.lua:472 from inside the hook is
`pcall(load("a='joao'+1"))`. A chunk built by `load()` has `defline 0` and `nupvals 0` BY DESIGN, so item 426's
"the hook re-enters the root chunk" reading was wrong -- the defline-0 function is the loaded fragment, and the
duplicate banner has nothing to do with it.

Three fixes were tried against the surviving bail (`op=51 idx=1 nupvals=0 defline=0`):

* publish `cur_fn = fn.as.fn` around `wb_lv_call_lua_results` -- correct, KEPT (commit 47fd5f4), does not fix this;
* save/restore `cur_fn`/`cur_cf` across `wb_lv_pcall`'s `setjmp` -- no effect on the bail, reverted here so it can
  be re-applied with evidence rather than hope;
* teach `GETUPVAL`/`SETUPVAL` that `_ENV` lives at index `nup` -- no effect, because `p->nup` for the executing
  proto is 4, not 1: `idx=1` is a REAL upvalue of that proto and the frame simply is not that function.

So the frame identity is still wrong after an error is caught, and the catch that returns is not
`wb_lv_pcall`'s. Next step: print `L->cur_fn->defline` at every `wb_lv_pop_catch` exit and at `wb_lv_call_value`'s
error return, so the exact unwind path that leaves the wrong function published is named instead of assumed.

## 428: the VM column has never run calls.lua -- it bails and the AST re-runs the chunk

Ran calls.lua under `WUA_VM=1 WUA_BCDBG=1` against the last green build:

    BC: compile=1 ncode=1903
    BC: BAIL at pc=12/18 line=101 op=51 a=1 b=0 c=0 bx=1
    BC: BAIL at pc=377/1903 line=101 op=38 a=9 b=1 c=0 bx=0
    BC: ran, unsupported=1        <- the AST re-runs the WHOLE chunk

So "calls.lua passes on the VM" has always meant "the VM refused it at line 101 and the AST ran it". The suite
matrix's VM column therefore overstates native coverage for every file that bails. The bail is the same
`GETUPVAL` refusal as db.lua:473, one instruction family, two files.

`self_fn` -- resolving upvalues/_ENV from the frame's own function instead of the ambient `cur_fn` -- removes that
bail: calls.lua then runs NATIVELY and fails at line 119 on `deep(30000)` with "stack overflow", because the VM has
no tail calls at all. PUC's `luaD_pretailcall` reuses the CallInfo; ours compiles `return f(...)` to
`CALLALL`+`RETVAR`, which recurses in C. Every earlier build only "passed" this test because the AST ran it.

That makes VM tail calls the next real piece of work, in this order:
1. `self_fn` (bails at GETUPVAL disappear, db.lua advances past :446 to :474 with zero bails);
2. a `BC_TAILCALL` for `return f(...)` whose callee is a Lua closure, reusing the frame: close <close> slots, copy
   args down to R[0..n), swap `p`/`self_fn`/cells, re-enter after the root registration and frame push;
3. only then is the VM matrix a measurement of the VM.

A/B measured while chasing this, recorded so it is not retried blindly: restoring `cur_fn` across
`cfn_pcall`'s setjmp fixes db.lua:446 (advances to :474, zero bails) but breaks tail recursion
(calls.lua:119 stack overflow); restoring only `cur_cf` is harmless. Both reverted.

## 430: VM tail calls exist now -- `deep(30000)` works, calls.lua runs natively to :278

Three changes, each measured:

**`BC_TAILCALL`** (emitted for `return f(<fixed args>)`). PUC's shape, per lvm.c/luaD_pretailcall: close the
frame's `<close>` slots, move the arguments down to R[0..n), nil-fill missing parameters, swap `p`/`self_fn`/
`cells`, update the frame row in place, and re-enter the dispatch at pc 0 of the new proto. The GC root, register
window and frame row are the SAME -- nothing is registered twice, which is what capped depth before (64 vmroots).
Vararg callees and C functions take a slow path that still returns from the same frame.

    probe `deep(30000)`        stack overflow -> 101 101
    calls.lua (VM)            :119 (stack overflow) -> :174 -> :278
    matrix                    91/94 before the __call work; no new failures outside calls.lua

**`__call` chains unwrapped iteratively** (`wb_lv_call_value`), and inside `L_TAILCALL` before the frame swap.
calls.lua:171-187 builds 100 links of `setmetatable({}, {__call = ...})` and recurses 10000 times THROUGH them;
one C frame per link overflowed even with proper tail calls, because the chain is traversed before a tail call
exists. PUC walks it in `luaD_pretailcall`'s `retry:` loop.

**`self_fn`**: upvalues, `_ENV` and `CLOSURE` resolve from the frame's own function (`self_fn`, captured at
`bc_run_body` entry) instead of ambient `cur_fn`, which a return hook, a C callback or a caught error can leave
pointing elsewhere. This is what removed calls.lua's line-101 `GETUPVAL` bail, i.e. what let the file run on the
VM at all (item 428).

**The trade, stated plainly:** calls.lua used to be "green" on the VM column because the VM refused the chunk at
:101 and the AST re-ran it. It is now RED at :278 -- natively, in the VM -- and the AST still passes it. That is
progress disguised as a regression: the matrix's VM column finally measures the VM for this file.

**Next**: calls.lua:277 `a,b,c,d = ret2(f()), ret2(f())` expects `1,1,2,nil` -- a multi-assignment where every
value but the LAST must be truncated to one. That is the `C==0` overload of item 413 again, now in the assignment
path rather than a table constructor.

## 431: `expr()` emitting C==1 is NOT the lever -- it moves db.lua backwards

Tried the structural form of item 413: `expr()`'s N_CALL now emits `BC_CALL ... c=1` (one result), leaving `c=0`
to mean "expands only", which `compile_args_at` and `CALLALL` already produce. `expr_multi()` -- `local a,b = f()`
-- already emits `c=nres` and is untouched.

Measured:

    calls.lua (VM)   :278 -> :278     (no change)
    db.lua    (VM)   :446 -> :360     (a WORSE, earlier failure)
    everything else  green

So the change is not the fix and it costs ground: some consumer of `expr()`'s result relies on the expansion
being available in consecutive registers, and truncating at emission removes it. PUC decides this per USE, not per
expression: `luaK_exp2nextreg` calls `luaK_setoneret` on a VCALL when one value is wanted, while
`luaK_setmultret`/`luaK_setreturns` is used in the expanding positions.

The lever therefore has to be a consumer-side helper that rewrites the just-emitted call instruction to one result
(`single_result(s, at)`), applied at exactly the sites that want one value: binary/unary operands, a single
assignment value, non-final table items, and every call argument except a trailing one. Reverted; tree green at
75c957a (calls.lua :278 on the VM, AST green; db.lua :446 VM / :411 AST).

## 432: consumer-side truncation + constructor expansion close db.lua:446 (now :474)

Two changes, both per-use decisions rather than per-expression ones:

* `single_result(s)` rewrites the instruction just emitted to ONE result when it is a `BC_CALL` with C==0. Applied
  to every non-final value of a multiple assignment and to every non-final table-constructor item. This is PUC's
  `luaK_setoneret`, applied where the value is USED (item 431 established that putting it in `expr()` costs ground).
* the constructor's expanding last argument now goes through `compile_args_at`, so the inner call is a
  `BC_CALLALL` and the outer emit is `BC_CALLVAR`, instead of a plain call that published nothing.

    db.lua (VM)   :446 -> :474
    matrix        91/94, only calls.lua/vm and db.lua (both executors) red

Probe for the assignment case, which is still wrong and now precisely characterized:

    local function f() return 1,2,30,4 end; local function ret2(a,b) return a,b end
    local a,b,c,d = ret2(f()), ret2(f())
    PUC  1 1 2 nil      VM  1 1 nil nil      AST  1 1 2 nil
    local p,q = ret2(f())
    PUC  1 2            VM  1 nil            AST  1 2

Both come from `expr_multi()`, whose argument loop compiles each argument with `expr()`: a TRAILING call there is
not expanded, so `ret2(f())` is called with ONE argument. Routing it through `compile_args_at` + `BC_CALLVAR`
(c=3, bx=nres) was tried and made it worse -- `1 nil nil nil`, plus new failures in pm.lua:158 and errors.lua:397 --
so the C/BX encoding of CALLVAR's result count is not what that emit assumed and must be read out of `L_CALLVAR`
before it is tried again.

## 433: the CALLVAR result count is `c==1 && bx=N` -- the truncation is exact, the build crashes

Read the encoding out of `L_CALLVAR` instead of assuming it (item 432 guessed and made things worse):

    int nres3 = (BC_C(I) == 3) ? BC_BX(I) : 0;        /* current */
    int nvt = (BC_C(I) == 1 || BC_C(I) == 2) ? last_n : va_n;

c==3 takes its ARGUMENTS from the frame's varargs (`va_n`), which is why item 432's emit produced garbage: it
wanted last_n arguments. The encoding that means "arguments from the previous expansion, exactly N results" is
`c == 1` (nvt = last_n) with `bx = N`, so `nres3` has to accept c==1 as well. No other c==1 site passes a non-zero
bx, so existing code is unaffected.

With that, plus `expr_multi` emitting `BC_CALLVAR base, nargs, 1, nres` for a trailing call argument, the probe is
EXACT:

    local a,b,c,d = ret2(f()), ret2(f())     PUC 1 1 2 nil   ours 1 1 2 nil
    local p,q = ret2(f())                    PUC 1 2         ours 1 2
    {ret2(f()), ret2(f())}                   PUC 3 1 1       ours 3 1 1

But calls.lua then dies with **0xC0000005** (no message, no line), and the standalone probes for the same
constructs all pass, so the fault is in another construct that now reaches the new path. Reverted to 390f890
rather than ship a crash; the two edits to re-apply are one line in `L_CALLVAR` and the trailing-argument branch in
`expr_multi`, and the next step is a line-bisect of calls.lua with them applied (the technique that localized
db.lua's :25 to a three-line `while ... break ... end` shape).

## 434: trailing-argument expansion in `expr_multi` -- calls.lua :278 -> :400

The two edits of item 433, applied correctly this time (`BC_CALLVAR base, nargs, 1, nres` for a trailing call
argument, and `nres3` accepting c==1):

    a,b,c,d = ret2(f()), ret2(f())    PUC 1 1 2 nil   ours 1 1 2 nil
    local p,q = ret2(f())             PUC 1 2         ours 1 2
    {ret2(f()), ret2(f())}            PUC 3 1 1       ours 3 1 1

    calls.lua (VM)   :278 -> :400
    matrix           91/94, unchanged reds (calls/vm :400, db/vm :474, db/ast :411)

The earlier 0xC0000005 was a build in which only half the patch had applied (the anchor text for the `expr_multi`
branch did not match, and the verification I wrote printed the right answer for the wrong reason): with both halves
in place there is no crash. Worth remembering when a patch "half applies" -- verify the RESULTING CODE, not the
replace() return.

**Next**: calls.lua:400.

## 435: calls.lua:400 is the dump/undump upvalue contract -- three divergences measured

Probe (`string.dump` a closure over `a, b`, `load(d, "", "b", nil)`, call it, inspect upvalues):

    local a, b = 20, 30
    local x = load(string.dump(function (x) if x == "set" then a = 10+b; b = b+1 else return a end end), "", "b", nil)

    PUC   #dump 152   x() -> nil    setupvalue(x,1,"hi") -> "a"    (name preserved, value FRESH/nil)
    VM    #dump 53    x() -> 20     setupvalue(x,1,"hi") -> "b"    (value carried over, name order wrong)
    AST   #dump 53    x() -> nil    setupvalue(x,1,"hi") -> "a"    (correct)

The load-time contract in `lua_load`/`luaF_newLclosure` for a binary chunk is: the dumped closure carries upvalue
NAMES and COUNT, never VALUES -- the loader creates n fresh upvalues initialised to nil (or to the `_ENV` table
when the name is `_ENV`), which is exactly what the AST path does (`wb_lv_host.c`, the `cp->upname[ui] == "_ENV"`
loop). The VM path instead reaches the SOURCE closure's upvalue, so `x()` answers 20 and the first upvalue reports
`b`.

The 53-vs-152 byte dump difference is expected -- this engine dumps its own bytecode, not PUC's -- and the test
only round-trips through its own loader, so it is not the failure.

Next: make the VM-side binary load build fresh upvalue boxes from the proto's upnames (nil or `_ENV`), the way the
AST loader already does, instead of wiring the loaded closure to the creator's boxes.

## 436: binary load now builds FRESH upvalue cells for the VM (calls.lua :400 -> :404)

`dump_reload` gave the AST path fresh boxes but copied the `upvals` array by struct assignment, so a reloaded
closure on the VM still pointed at its CREATOR's cells:

    string.dump(function() ... a, b ... end) -> load(..., "b") -> x()
    PUC  nil        VM (before) 20        VM (now) nil
    debug.setupvalue(x,1,"hi")  PUC "a"   ours "b"

Fixed by allocating `cp->upvals` + one fresh cell per upvalue (nil, or the globals table for `_ENV`) when the
reloaded function carries bytecode. calls.lua :400 -> :404, no other file changed state.

**Still wrong: the upvalue ORDER.** `debug.setupvalue(x, 1, "hi")` reports `"b"` where the reference reports `"a"`.
PUC's `assignment` parses the TARGET list before the value expressions, so upvalue indices follow the order names
appear on the LEFT; our compiler emits the right-hand side first, registering `b` before `a` for `a = 10+b`.
Pre-resolving the name targets with `resolve_upval` before compiling the values DOES fix the reported name -- and
breaks the chunk at calls.lua:1, so it is reverted here. The next attempt has to keep whatever the chunk-level
`_ENV` resolution expects (the pre-pass ran outside the scope where `resolve_upval` is valid).

## 437: upvalue ORDER is a PARSER question -- pre-resolving in the compiler shifts live indices

Two attempts at the `debug.setupvalue(x,1,...) == "a"` ordering, both reverted:

1. pre-resolve every `N_NAME` target whose node carries `i >= 0` -- fixed the reported name, broke the chunk:
   `calls.lua:1: attempt to perform arithmetic on a nil value (global 'a1')`.
2. the same with guards (skip `_ENV`, only inside a nested function) -- identical failure, so neither guard was
   the issue.

Read `resolve_upval` afterwards and the reason is plain: it scans the parent for a CELL and CHAINS to the
grandparent, appending `(instack, cellidx)` to `s->ups[]`. The name nodes already carry their upvalue index from
the PARSER (`tx->i`), so calling `resolve_upval` early APPENDS an entry and shifts every index the parser had
already assigned -- `a1` then reads the wrong cell (nil) and the arithmetic fails.

So the ordering is decided during parsing, not during bytecode emission, and the fix belongs in `wb_lv_parse.c`'s
assignment node: resolve the target list before the value expressions, exactly as PUC's `assignment`/`restassign`
parse the target list first. A compiler-side pre-pass cannot express this without renumbering.

## 438: the parser already HAS the ordered upvalue list -- bc.c recomputes it instead

Chased the ordering a third time with a `cellidx < 0` guard in `resolve_upval` (a local whose slot is not assigned
yet must not be captured): `setupvalue(x,1,"hi")` returns `"a"` -- correct -- but calls.lua:1 still fails with
`arithmetic on a nil value (global 'a1')`, so the -1-slot theory was wrong too. Reverted.

What the parser actually holds (wb_lv_parse.c):

    e->i = sc_decl(P, e->name);          /* the DECLARATION a name resolves to, at parse time */
    P->ups[myfn].decl[u]                 /* per-function upvalue list, in first-use order */
    P->nups / struct uplist { decl[], n }

Two independent upvalue registries exist: the parser's (correct order, right declaration ids) and bc.c's
`ups[]/upn[]` pair list, rebuilt at compile time by `resolve_upval` in COMPILE order -- which is why the RHS
numbering wins. Nothing in bc.c consults the parser's list, even though it is the exact thing needed.

So the fix is not another pre-pass. Either (a) bc.c consumes `P->ups[fn]` and emits indices from it, or (b) a
post-pass at function end builds the permutation (bc's order -> parser's order) and rewrites every GETUPVAL /
SETUPVAL bx operand plus `upn[]`. (b) is contained: ~30 lines, one pass over the proto's code, no effect on name
resolution or scope analysis. Shadowing is safe because both sides key on the declaration, not the string.

## 439: the LHS pre-pass was never the regression -- calls.lua :404 -> :434, and 437/438 were misattributed

Correcting items 437 and 438. Both blamed `calls.lua:1: arithmetic on a nil value (global 'a1')` on the compiler
pre-resolve pass and reverted it. That attribution was WRONG, and the way it went wrong is worth recording:

* `calls.lua:434` (inside the 200-upvalue `do` block) fails on the OLD build too. The old build never reached it
  because it died earlier at :404 -- so the error line changed when the pre-pass landed, and I read "a new failure
  appeared" instead of "the old failure is gone and the next one is showing".
* Reproduced on both builds directly: a standalone copy of lines 414-435 fails identically with and without the
  pre-pass, and `WUA_BCDUMP` output for the two builds is byte-identical.

So the pre-pass (register target names before compiling values, `s->parent` only, `_ENV` excluded) is committed:

    calls.lua VM   :404 -> :434      matrix 91/94, reds unchanged (calls/vm :434, db/vm :474, db/ast :411)

and `debug.setupvalue(x,1,"hi")` now reports `"a"`, matching the reference.

**Next**: calls.lua:434 is `debug.upvaluejoin(f, i, h, 1)` over 200 upvalues followed by `f() == 10*nup`. The
standalone reproducer is `probes/zz_200b.lua` (lines 414-435 of calls.lua); it fails on every build so far with
`arithmetic on a nil value (global 'a1')`, i.e. the join does not reach the reloaded closure's cells.

Lesson for the log: when a suite's failure LINE moves forward after a change, that is progress; verify against the
previous build before calling it a regression.

## 440: a reloaded closure has NO bytecode -- that is the 200-upvalue failure (calls.lua:434)

`debug.upvaluejoin(f, 1, h, 1)` printed nothing on a 200-upvalue closure reloaded from `string.dump`. Instrumenting
the guards (`WUA_UJDBG`) gave the answer in one run:

    UJ f1bc=0 f2bc=0x2baaf952bc8 f1up=0 f2up=0x2baaf9e3458 nup1=-1 nup2=1 nv1=0 nv2=1 i1=1 i2=1

`f1->bc == NULL && f1->upvals == NULL` -- the reloaded closure has no bytecode proto and no VM cells, while the
same object reports `nup=200 upbox=... nupbox=200` to `debug.getupvalue` (`WUA_UPDBG`). Both are right: `load` of a
dumped chunk builds an AST-side closure (upbox only), so the VM never runs it and falls back; `dump_reload`'s
`if (cp->bc && cp->nup > 0)` block from item 436 therefore never fires for it either.

So `debug.upvaluejoin` takes its FAST path for VM closures, its box path otherwise -- and for this shape the fast
path is unreachable (no bc) while the box path rebinds `upbox` that `getupvalue` does not read back for a
bc-less function. The simple 2-upvalue case works (`after: 10`), which is why this stayed hidden.

Also measured, same area: `pcall(debug.upvaluejoin, f, 1, h, 1)` yields `true nil` where the reference yields
`true` -- upvaluejoin must return NO results, not one nil.

**Next**: decide whether `load` of a dumped chunk should revive a `bc_proto` (so the VM runs it and items 436/439
apply) or whether the box path must be authoritative for bc-less closures. The first is the one that makes the
dump path a real bytecode round-trip.

## 441: `debug.upvaluejoin` returns no results (was: one nil)

    pcall(debug.upvaluejoin, f, 1, h, 1)
    PUC  true
    ours true nil     ->   true

Both success paths (VM cell rebind and box rebind) now `return wb_lv_multi_value(L, NULL, 0)`, the engine's
zero-results idiom. closure/calls/db/errors/pm/sort/strings/locals/coroutine/gc unchanged.

Note on reading calls.lua's failure line: the 200-upvalue block reports the INNER chunk's line
(`calls.lua:1: attempt to perform arithmetic on a nil value (global 'a1')`) rather than the outer assert's line,
so this is the same failure item 440 describes, not an earlier one. The place to confirm is the message, not the
number.

## 442: `string.dump` is a POINTER STUB, not a serialisation -- the root of the dump/load gaps

Read `cfn_dump` (wb_lv_string.c). It writes, in order: the 15-byte header, the two sentinels, a 5-byte body magic,
one 'P'/'S' strip byte, `plen = 8`, **`memcpy(buf + o, &fp, 8)` -- the address of the live `wb_lv_func`**, and a
checksum over bytes 31..49. Total 53 bytes, which matches the measured length.

So `string.dump` produces an in-process handle: the "chunk" is a pointer plus a checksum. `load(..., "b")` can only
get a function back while that address is still meaningful, and what comes back is an AST-side closure
(`bc == NULL`, item 440) -- hence every symptom in this area:

* dumped closures carry no bytecode, so the VM never runs them (440);
* `debug.upvaluejoin` on them takes the box path, which `getupvalue` does not read back (440);
* the size comparison against PUC (53 vs 152) is not a format difference, it is the absence of a format;
* anything that persists a dump to disk and reloads it in a new process cannot work.

The official suite does not catch this because it only round-trips in-process (`load(string.dump(f))`), which a
pointer satisfies.

**Next (real work, not a patch)**: serialise the proto tree in our own format -- per proto: code words, constants
(int/num/string/boolean/nil), upvalue names, nparams/is_vararg, defline, and the nested protos; then have
`load("b")` rebuild `bc_proto`s so the VM runs dumped code. That also makes `dump_reload`'s bytecode branch (436)
and the upvalue cells reachable, which is what calls.lua:428-434 expects.

## 443: real binary chunks -- the proto tree is serialised, and the VM runs reloaded code

Item 442 found `string.dump` writing a live pointer. It now writes the proto tree, in our own format (native byte
order, documented):

    per proto: code[ins,bx,line], constants[nil/int/num/bool/str], nparams, isvararg, defline, endline,
               maxregs, has_env, may_alloc, ncells, upvalue names + updesc, rname[], name, src, then kids[]

and `load` rebuilds `bc_proto`s, so a reloaded closure has a REAL `bc` and the VM executes it. Measured:

    string.dump(function (x) return x + 1 end)    423 bytes, header magic "WuaB1" at offset 31
    string.dump(closure over a,b)                 605 bytes (was 53)
    load(dump) -> x()                              nil  (fresh upvalues, as the reference)

No test moved: 33/36 on the sampled matrix, reds unchanged (calls/vm, db/vm, db/ast).

**The remaining gap is one layer down and now precisely located**: in
`Probezz_uj2`/calls.lua's 200-local block, `f0 = load(prog)()` is an AST-side closure (`fp->bc == NULL`), so
`string.dump(f0)` still takes the legacy 53-byte pointer path -- the chunk with 200 locals is not being compiled.
That is why `debug.upvaluejoin(f, ...)` still lands on the box path there. Next: find out why the 200-local chunk
is refused by the compiler (`WUA_BCDBG`/`BC_BAIL`), since with a compiled `f0` the whole path from 428 to 434
follows from this item.

## 444: strip must erase line info; the upvalue cap was 32; and a nested-capture bug behind the dump path

Three findings from pushing the binary chunk path:

1. **strip.** `load(string.dump(f, true))` must report NO activelines (db.lua:57). The serialiser now writes
   `line = -1` for every instruction when strip is set, so the reloaded proto has no line information.
   db.lua returns to :411 (AST) / :474 (VM).

2. **the compiler capped upvalues at 32.** `bcst.ups[32]` and `s->nups >= 32` refused any closure capturing more,
   which silently sent it to the AST -- and an AST closure cannot dump bytecode. Raised to 256 (PUC's MAXUPVAL is
   255). With that, calls.lua's 200-upvalue case round-trips for the first time: `string.dump` 6776 bytes (PUC
   7865), `load(dump)()` after 200 `debug.upvaluejoin` calls answers **2000**, exactly like the reference.

3. **compiling a body at dump time breaks nested capture.**
   `string.dump` of a closure that has no proto (anything created at runtime through `load`) was made to compile
   the body on the spot (`wb_lv_bc_compile_up`, with the closure's own upnames pre-seeded so upvalue references
   resolve). Single-upvalue cases work, but nested closures lose the OUTER capture: minimal reproducer

       local a = function (x) return function (y) return function (z) return x+y+z end end end
       local b = load(string.dump(a))
       PUC  b(1)(2)(3) -> 6        ours -> 5     (x reads nil, y+z survives)

   so the on-demand compile is REVERTED here; AST closures keep the in-process pointer stanza, which is correct
   for them. The compiler-side infrastructure that made it possible (`wb_lv_bc_compile_up` with pre-set upvalues,
   256-entry upvalue table, strip-aware serialiser) is kept.

**Next**: the nested-capture loss in 3. The reproducer is `probes/zz_nest.lua`; the suspect is the kid proto's
`updesc` (instack/cell index) for a capture that must reach the GRANDPARENT, plus whether the parent frame
allocates a cell for a captured PARAMETER on entry in the recompiled proto.

## 445: updesc is PAIRS (that was the nested-capture bug); calls.lua is GREEN on the VM

`bc_proto.updesc` is an INTERLEAVED pair array -- `updesc[2u] = instack`, `updesc[2u+1] = index` -- which
`L_CLOSURE` reads directly. The serialiser wrote ONE int per upvalue, so every capture after the first lost its
index: a grandchild pointed at upvalue 0 twice and read the wrong cell.

    local a = function (x) return function (y) return function (z) return x+y+z end end end
    load(string.dump(a))(1)(2)(3)      PUC 6   was 5 (y read x's cell)   now 6

That was the whole of item 444's "nested capture" symptom, and it was never about the dump-time compile.

With pairs serialised, the on-demand compile of unsaved bodies works too: a runtime closure over 200 upvalues
dumps as 7576 bytes (PUC 7865) and, after 200 `debug.upvaluejoin` calls, answers 2000 like the reference.

**calls.lua now PASSES on the VM.** The remaining red is the same file on the AST executor (`:404`,
`debug.setupvalue(x,1,"hi") == "a"`), and the mechanism is now clear: the AST builds a closure's upvalue list in
READ order (`b` before `a` for `a = 10+b`), while the compiler uses the target-first order of `restassign`
(item 439). The preset list handed to the dump-time compile therefore arrives as `b,a`. Fixing it in the AST's
closure construction is the last piece of this file.

Matrix 33/36: calls/vm green, calls/ast :404, db/ast :411, db/vm :474.

## 446: the top-level proto had no upname/updesc -- AST dumps answered empty upvalue names

Only the KID path in the compiler filled `upname`/`updesc`; the entry proto set `p->nup = s.nups` and nothing else.
For a body compiled on its own (the dump path) that meant `nup > 0` with `upname == NULL`, so the reloaded closure
reported an EMPTY upvalue name and `setupvalue` returned nil:

    local f = function (x) if x == "set" then a = 10+b; b = b+1 else return a end end
    debug.getupvalue(load(string.dump(f)), 1)     PUC -> a     AST -> (empty) before, a now

The entry proto now fills both from `s.upn` / `s.ups`, exactly as the kid path does.

calls.lua: VM green, AST :1 (the 200-upvalue block, reached instead of :404). Matrix 25/28 with db/ast :411 and
db/vm :474.

## 447: upvaluejoin shares ONE cell across both views -- calls.lua GREEN on both executors

The join was split in two: a compiled-closure path that rebound `upvals` and a box path that rebound `upbox`.
A closure reloaded from a dump has BOTH arrays, so joining from an AST closure rebound one and the other view kept
reading the old cell -- the AST executor then saw nil for every joined upvalue.

Both arrays hold the same kind of pointer (`wb_lv_value *` is a cell either way), so one join now rebinds BOTH of
f1's arrays to f2's cell. Indices are validated FIRST, because `pcall(debug.upvaluejoin, foo1, 3, ...)` on a
two-upvalue closure must raise "invalid upvalue index" (closure.lua:273-275) rather than quietly do nothing.

    calls.lua    VM green, AST green
    closure.lua  VM green, AST green
    matrix       52/54 -- only db.lua remains: VM :474, AST :411

## 448: db.lua is the last red -- two distinct causes, both located

    db.lua VM  :474   debug.getinfo(2,"l").currentline == l  inside a line hook
    db.lua AST :411   select(2, debug.getlocal(2,3)) == 1    (the caller's (a+1) temporary)

**VM :474.** The line hook is installed by a call hook on `a:f(a,b,...)` (db.lua:468-482). PUC's level numbering
inside a hook is level 1 = the hook function, level 2 = the function where the event fired. The trace from
`WUA_TRACE` shows our level 2 resolving to a frame labelled `f:474` -- i.e. the HOOK's own body (defline 474,
the line the hook is defined on) instead of the triggering frame `f` (defline 467). So the hook body is being
counted as level 1 *and* the level arithmetic still lands on it, or an extra C frame sits between. Next: dump the
frame stack at hook entry (defline/name per frame) and compare against PUC's `lua_getstack` walk.

**AST :411.** `debug.getlocal(2, 3)` must report the CALLER's expression temporary `(a+1)` with value 1. The VM
found these with `ftops[]` (item 422, per-frame call base). The AST executor evaluates binop operands into C locals,
not into addressable env slots, so there is nothing to expose: this needs temporary slots in the AST environment, or
the AST path staying a fallback for chunks the compiler refuses (db.lua is one of them).

Matrix meanwhile: 52/54, calls.lua and closure.lua green on both executors.

## 449: hook frames -- record the TRIGGERING frame, and db.lua's VM run moves :474 -> :514

`debug.getinfo(2)` inside a hook answers the frame the event fired FOR. Our arithmetic assumed the hook's own
frame was innermost, but the hook body is a Lua frame reached through a C call, so levels landed one frame short:
level 2 returned the hook itself, and `currentline` was the hook's line instead of the event's.

`wb_lv` now records `hook_trig` (the frame index at fire time) and `hook_line` (the event's line). Inside a hook,
level 1 is the hook body and level k >= 2 is `hook_trig - (k - 2)`, with `currentline` taken from `hook_line` for
level 2. Measured: the frame stack at fire time was `nf=1: [0]=chunk:0`, confirming the hook frame is pushed by
the C call afterwards rather than by the VM loop.

    db.lua VM   :474 -> :514      (matrix 26/28; db/ast still :411)

**Next**: db.lua:513-514 is the RETURN hook -- `debug.sethook(aux, "r"); foo(100,200)` must let `aux` see
`debug.getinfo(2).name == "foo"` and `collectlocals(2)` == {a=100,b=200,c=10,d=20}. So `fire_call_hook` /
`fire_return_hook` need the same trigger-frame recording, and the frame's NAME has to resolve to the call-site
name ("foo") the way PUC's `getfuncname` does from the calling instruction.

## 450: db.lua:514 needs the CALL-SITE name on the frame, and `foo(a,b)` does not publish one

Probe of a RETURN hook (`debug.sethook(aux,"r"); foo(100,200)`):

    PUC  ev=ret name=foo   what=Lua
    VM   ev=ret name=nil   what=Lua      <- the frame exists, its NAME is missing

Per-frame names ARE recorded (`fnames[512]`, `fnamed[512]`, set at frame push from `pending_name`), but `foo`'s
frame is pushed with `pending_name == NULL` (so `fnamed == 0` and the name reads "?"), because a plain
`name(args)` call of a LOCAL function publishes no call-site name. PUC's `getfuncname` reads it off the CALL
instruction's operand instead of a pending slot.

Two attempts, both reverted: taking `nm` from `fn->name` (the closure name, unset for VM closures) and taking it
from `fnames[idx]` when `fnamed` (no name was recorded). The second also turned locals.lua:576 red, which is the
same naming surface used by tracebacks -- so the fix must not change `nm` globally.

**Next**: publish the call-site name for a plain name call from the VM's own debug data
(`bc_proto.cname[pc]`, already filled per call instruction by `note_call`), storing it into `pending_name` right
before the frame push, so `fnames[]` gets "foo" like the reference. Then `getinfo(2).name` reads it through the
existing `fnamed` path and nothing else moves.

## 451: the hook-frame change is REVERTED -- it moved db.lua but broke locals.lua's traceback

Item 449 recorded db.lua's VM run advancing :474 -> :514 by resolving `getinfo(2)` inside a hook from the recorded
trigger frame. That change is now reverted: locals.lua:576 went red on BOTH executors, and :576 is `checktable`
comparing traceback rows taken from inside a return hook. The same level mapping serves `debug.getinfo` and the
traceback writer, so shifting one shifted the other.

Verified after the revert: 34/36 on the sampled matrix, reds are db.lua only (VM :474, AST :411), locals green.

**Next (the coupling is the point)**: the trigger-frame mapping has to be applied in the traceback writer at the
same time as in `d_getinfo`, so a row printed from inside a hook names the frame the event fired for AND the levels
stay consistent. Re-doing 449's three-line change without that is what cost this round.

## 452: full official-suite sweep -- 140/146, and only db.lua is a real divergence

All 73 files, both executors (146 runs), current tree (739f293):

    green 140
    all.lua  :44  both executors   -- harness file: the reference fails it too in this standalone
                                      setup (main.lua:41 attempt to index a nil value), so not a gap
    big.lua  :56  both executors   -- reference fails identically: "attempt to yield from outside a coroutine"
    db.lua   :411 ast / (VM dies without a line) -- the ONLY real divergence left

So the honest score is 142/146 against what the reference can actually do here, and db.lua is the last file.

## 453: RETURN hooks fire with the frame still active, and frames are named by their call site

Three defects, all on the same surface, all measured against the reference:

1. **The return hook fired AFTER the callee's frame was popped.** PUC fires it in `luaD_poscall` while the frame
   is still on the stack, so `debug.getinfo(2)` inside it names the function that returned. Ours popped first, and
   `getinfo(2)` found nothing (frame out of range) -- `trace[#trace+1] = event.." "..debug.getinfo(2).name` wrote
   "return nil" (locals.lua:788). The hook now fires just before the pop, and the four post-call firings in the VM
   fast paths are gone (they would double-fire).

2. **`hooking_call` was set for RETURN events too**, so `d_getinfo` answered level 2 from `hooking_fn` -- a callee
   with no frame -- instead of the returning frame. Only a CALL event has a not-yet-pushed callee:
   `set_callee = (bit == 1) && !L->in_hook`.

3. **A frame's name comes from its CALL SITE**, not from the closure (`fn->name` is NULL for VM closures). The VM
   push now records `fnamed[vslot]` alongside `fnames[vslot]` (it recorded no `fnamed` at all), and `d_getinfo`
   takes `nm` from `fnames[idx]` when `fnamed[idx]`. Requiring `pending_what` as well, as before, left every plain
   `f(a,b)` frame unnamed.

    probe: debug.sethook(aux,"r"); foo(100,200)
    PUC  ev=ret name=foo        ours was name=nil        now name=foo

Full sweep unchanged at 140/146 (all.lua and big.lua fail for the reference too; db.lua is the only real red).

## 454: the line-hook trigger mapping still costs locals.lua -- and the failure is now an EVENT SHIFT

Re-applied on top of 453 (so names resolve from the call site), with the trigger explicitly cleared for
call/return events:

    db.lua VM     :474 -> :535     (moves, as in 449)
    locals.lua    :576             (breaks, as in 451)

Instrumented `checktable` (probe copy of locals.lua) to print both tables instead of asserting:

    got : return close | return foo | x | return foo | return =chunk
    want: return sethook | return close | x | return close | return foo

So the NAMES are right and the SEQUENCE is shifted by one event: the reference's first row ("return sethook", the
return event of the `debug.sethook` CALL that armed the hook) never reaches the trace, and every later row lands
one position early. This is not a naming problem any more -- it is a missing return event at arming time, which is
why both earlier attempts at the level arithmetic looked like they "broke locals" when they actually exposed this.

Reverted to HEAD again (140/146, db.lua only). **Next**: find why the return event for the arming call is not
delivered -- `debug.sethook` is a C function, so `fire_hook(L, 2, ...)` in the C-return path is the place, and the
hook mask is armed *during* that call, so the event may be dropped by an `in_hook`/mask check that runs before the
mask is set.

## 455: the trigger was UNINITIALISED -- `hook_trig == 0` looked like "frame 0"

Both earlier attempts at the hook trigger-frame mapping (449, 454) "broke locals.lua". The cause was not the level
arithmetic at all: `wb_lv` is calloc'd, so `hook_trig` started at 0 and every call/return hook satisfied
`hook_trig >= 0`, taking the line-hook branch and resolving level 2 to frame 0 -- the chunk -- which is exactly the
"=chunk" rows that showed up in the instrumented `checktable`.

    L->hook_trig = -1;      /* no hook event in flight */

With that, the trigger mapping is safe: **locals.lua green, db.lua VM :474 -> :535**, matrix 26/28 with db the
only red (AST :411, VM :535).

Two turns were spent re-deriving a level-arithmetic theory for what was an initialisation bug. The check that
would have found it immediately: print the field's value at hook entry instead of only the derived index.

## 456: getinfo's transfer window -- built, measured, reverted (the values come from the wrong memory)

db.lua:527-545 walks `getinfo(2,"r").ftransfer/ntransfer` with `debug.getlocal(2, i)` for every call and return
event. Implemented: `hook_args/hook_nargs` (call window), `hook_retbuf/hook_nrets/hook_rft` (return window, results
starting at nparams+1 as the reference does), a `hooking_call` split in getinfo, and a getlocal branch for both
windows. Also found and fixed on the way: a Lua callee reached through the general path fired its RETURN event
twice (ours plus the one now fired inside `bc_run` with the frame still active).

Measured, with the probe matching the reference exactly:

    debug.sethook(hook,"cr"); foo(10,20,30)
    PUC  call ft=1 nt=3 [10,20,30]   return ft=4 nt=3 [10,20,30]
    ours call ft=1 nt=3 [10,20,30]   return ft=4 nt=3 [10,20,30]

but inside db.lua the collected values are TABLES where numbers are expected, i.e. the window pointer is reading
memory that belongs to something else by the time the hook runs. So the window has to be filled by COPYING the
values at fire time (like `hook_retbuf` already does) instead of pointing at the caller's register file, which the
hook's own C call frame can displace.

Reverted to HEAD: 140/146, db.lua the only real red. The next attempt starts from the copy-at-fire-time design.

## 457: a VM callee's RETURN event fired TWICE

`wc_run` already fires the return hook with the frame still active (item 453), and `wb_lv_call_value` fired it
again after `wb_lv_call_lua_results` returned. The probe showed it plainly:

    debug.sethook(hook,"cr"); foo(10,20,30)
    ours: call ft=1 nt=3 ... return ft=4 nt=3 ... return ft=4 nt=0     <- the extra one

The general path now fires only for callees that have no bytecode (the AST-only ones). Matrix 26/28, db.lua the only
red; locals/calls/closure/coroutine/errors/pm/gc/strings/sort/vararg/code/api/events unchanged.

## 458: the transfer window, second attempt -- copied values, still wrong inside db.lua

Copying the arguments at fire time (instead of pointing at the caller's registers) fixed the standalone probe's CALL
window but not the file: db.lua's params test STILL reads table addresses, and the RETURN window now reports one
value instead of three. Reverted again.

What the two attempts together establish, and what the next attempt must start from:

* the ENCODING is right -- `call ft=1 nt=nargs`, `return ft=nparams+1 nt=nresults`, values in order;
* db.lua does not read its values through the window I built: its hook calls `debug.getlocal(2, i)` with ABSOLUTE
  slot numbers, so the lookup goes through `wb_lv_debug_local` for a real frame, not through any window branch.
  PUC's level 2 in a call event is the CALLEE, whose slots 1..nparams ARE the arguments; ours has no frame there,
  so the query lands on the wrong frame and answers whatever that frame holds (a table).
* so the real work is in `debug.getlocal`'s slot model for hook levels, not in the hook window fields.

Reverted to HEAD (5e3031a): 140/146, db.lua the only real red.

