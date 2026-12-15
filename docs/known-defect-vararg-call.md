# Defect: a call taking `...` as an argument loses its result in value positions

Status: open, reproduced, workaround known (parentheses).  Not fixed.

## Minimal repro

```lua
local function f(...) return math.type(...) end
print(f(1))              -- Wua: (nothing)   reference: integer

local function fp(...) return (math.type(...)) end
print(fp(1))             -- Wua: integer     (parentheses fix it)

local function h(...) local a, b, c = f(...) return a, b, c end
print(h(1))              -- Wua: nil  integer  integer
```

## Narrowed: the loss is in the return statement, not the call

```
local function f2(...) return math.type(...) end
local a = f2(1)                      -- Wua: nil      ref: integer

local function f3(...) local v = math.type(...) return v end
print(f3(1))                         -- Wua: integer  (works)

local function f4(...) return (math.type(...)) end
print(f4(1))                         -- Wua: integer  (works)

local function f1(...) return math.type(1) end
print(f1(1))                         -- Wua: integer  (works, literal argument)
```

So the call itself is fine: assigning the call's result to a local inside the
function, or parenthesising it in return position, both work.  What fails is
`return <call>` where the call's argument list contains the vararg -- the
return statement yields zero values for it.  A normal (non-vararg) function and
a constant return value are unaffected.

## Scope

Any call whose argument list contains the vararg expression, used in a value
position (assignment, return, table constructor, another call's argument),
loses the call's result.  The callee may be Lua or C.  Constants, ordinary
arguments, and values routed through a local first are unaffected.

`return (f(...))` works because the parentheses force single-value evaluation;
the unparenthesised call is treated as producing multiple results and its value
is dropped.

## Ruled out: the tail-call fast path

`N_RETURN` has a fast path that turns a single-value `return <call>` into a
pending tail call.  Skipping that path when an argument is the vararg was
tested and did not change the behaviour, so the tail path is not the cause.
The loss is in the ordinary multi-return evaluation of a call whose last
argument is the vararg, used as the returned expression -- the same call in a
single-value context (assigned to a local) evaluates correctly.

## Ruled out (do not repeat these instrumentations)

With a forced rebuild (`mingw32-make -B CC=gcc wf`; plain `make` does not relink
`wf` and every earlier negative result was a stale binary):

- the AST C-call dispatcher at `wb_lv_eval.c:1200` is not on this path (a print
  there never fired);
- `wb_lv_call_multi` is not on this path;
- the native-closure path at `wb_lv_eval.c:1826` is not on this path;
- `wb_lv_call` *is* called for unrelated internal calls during these expressions
  (same callee pointer, same argument, including for a literal `math.type(1)`),
  so instrumenting it shows noise, not the bug.

## Next step

Read the expression compiler's handling of a call whose argument list contains
the vararg, and compare it with the parenthesised form, which already produces
the right result.  The result count for the unparenthesised call is being taken
from the vararg expansion rather than from the call.

## Also open

`warn` was missing and is now implemented (writes the message to stderr,
returns no values); that gap is closed.  Still open: `table.sort` does not raise on nil holes where
the reference raises "attempt to compare number with nil".  That symptom is a
consequence, not a separate bug: the sort takes its length from `#`, and `#` on
a holey table returns 1 in Wua (3 in the reference), so the sort only ever sees
one element and has nothing to compare.  A guard inside the sort could not fire
for that reason -- it was tried and removed.  Fixing `#` on holes would fix
both, but Lua leaves `#` indeterminate for tables with holes, so that is a
decision rather than an obvious fix.  `#` on `{1, nil, 3}`
is 1 in Wua and 3 in the reference; Lua leaves `#` indeterminate for holes, so
that one is a decision, not clearly a bug.

## Related: table.concat and table.sort are downstream of `#` on holes

`table.concat({1, nil, 3})` returns "1" in Wua and raises
"invalid value (nil) at index 2" in the reference.  The cause is the same
`#`-on-holes divergence: the default end index is `tlen(t)`, which is 1 for that
table, so the loop never reaches the nil.  Same for `table.sort` not raising on
holes.  Fixing `#` would fix both; that is tracked as a decision because Lua
leaves `#` indeterminate for tables with holes.
