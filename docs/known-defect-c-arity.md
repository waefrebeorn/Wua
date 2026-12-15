# C function returning zero values: RESOLVED (stale build, not a VM bug)

Resolved 2026-12-15.  The defect was real in the *source* but the binary under
test was stale: `mingw32-make CC=gcc` does not recompile and relink `build/wf.exe`,
so every fix already in the tree (t_insert/t_sort/t_move returning a zero-result
multi) was invisible and the reported symptom persisted.  Forcing
`mingw32-make -B CC=gcc wf` produced `0` for both arity probes and the harness
dropped from 17 to 15 divergences.

Lesson for this repo: always rebuild with `-B` and the `wf` target, and check the
binary mtime or print a version string before concluding a fix did not take
effect.  Several negative instrument results recorded below were produced by the
stale binary and are void.

## Reproducer

```
print(select("#", table.insert({}, 1)))                          -- Wua: 1   ref: 0
print(select("#", (function() return table.insert({}, 1) end)())) -- Wua: 1   ref: 0
```

Controls that pass:

```
local function z() end
print(select("#", z()))                                          -- 0   (correct)
print(select("#", string.gsub("a", "a", "b")))                   -- 2   (correct)
local a, b = table.insert({}, 1) print(select("#", a, b))        -- correct
```

Tail calls are correct (`return table.insert({}, 1)` in tail position yields
zero), which is why the tail path is not involved.

## What has been ruled out

- `table.insert` is a direct C function (`t_insert`, registered at
  `wb_lv_stdlib.c:423`), not a Lua wrapper.
- The AST C-call dispatcher at `wb_lv_eval.c:1200` is not the path: a print
  inside it never fired while the bug reproduced.
- `wb_lv_bc_run` is a bytecode serializer, not the interpreter.
- There is no `EX_CALL`-style symbol in the evaluator.
- Line 3166 (`else if (v.t == WB_LV_MULTI)`) is the GC marker for MULTI, not a
  result-expansion site. That lead was a dead end.
- The single-value wrapper `wb_lv_call` (`wb_lv_host.c:241`) discards
  `as.multi->n`, but the tail path and the assignment path do not use it for
  these cases, and the bug reproduces through a Lua wrapper that only returns.

## Shape of the defect

A C function returning a zero-count multi is materialized as one nil when its
results feed a call's argument expansion. Multi-result C calls are fine, and
zero-result Lua functions are fine, so it is specific to C functions in that
one expansion context.

## Next action

Find the call-expression evaluation used for argument position (the third site,
after the AST dispatcher and the serializer) and check whether a zero-count
multi is being converted to a single nil there. Patch, then require
`tools/gaps` probes `arity c0` and `arity c0 wrapped` to report 0 with no new
divergences.

Harness: `tools/gaps/gaps.py` (185 probes). Corpus entry: `arity c0`,
`arity c0 wrapped`.

## Void findings (produced by the stale binary)

The following were concluded while testing an old executable and are not
evidence about the current source: that the AST dispatcher at 1200 was not the
path, that wb_lv_call_multi was not hit, that the native-closure path at 1826
was not hit, and that wb_lv_call was not hit.  With a forced rebuild, wb_lv_call
*is* on the path (three calls for the c0/wrapped/two probes) and the arity
probes pass.

## What was actually wrong in the source

table.insert / table.sort / table.move returned a single nil instead of zero
values.  Fixed in the source before the stale-binary confusion; the fixes are
the ones in the earlier commits.

## Reproduction if it ever returns

```
print(select("#", table.insert({}, 1)))   -- must be 0
```
