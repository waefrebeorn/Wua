# Known defect: C function returning zero values yields one result in argument position

Status: open. Reproducer and triage rule are stable; the code site is not yet
identified. Nothing here is fixed.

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
