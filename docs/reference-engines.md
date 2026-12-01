# Reference engines (pulled sources, external, not vendored)

Kept under `C:\Users\eman5\AppData\Local\hermes\cache\scratch\engines\` so the repo stays dependency-free.

| engine | what it is | what it is used for here |
|---|---|---|
| `lua-5.4.8` | PUC reference implementation | semantics oracle. `lparser.c` (funcstat/body), `lcode.c` (register allocation, concat), `lvm.c`, `ldebug.c` (`luaG_findlocal`, `ci->top`) |
| `LuaJIT-2.1` | Mike Pall's trace JIT | interpreter/bytecode design: `lj_parse.c`, `lj_opt_*.c`, `vm_x86.dasm` |
| `luajit2-2.1-agentzh` | OpenResty LuaJIT fork | production interpreter patches, `lj_vm.S` |
| `gopher-lua-master` | pure-Go register VM | a second, much more readable register VM: call frames, upvalues, concat |

## What PUC actually does (read from `lua-5.4.8/src`)

`funcstat` (lparser.c) is three lines of policy worth copying: parse the name into an `expdesc`, call
`body()` -- which, for `a:f`, inserts a literal local named `self` BEFORE the parameter list -- then
`luaK_storevar(fs, &v, &b)`, i.e. **a function statement is an assignment of a closure** through exactly the
same store path as `t.f = function() end`. Wua's bytecode compiler now has to match that (patch in
`docs/patches/funcstat-base-resolution.patch`).

`luaK_exp2anyreg` / `luaK_exp2nextreg` decide the register a result lands in, and `codebinexpval` frees both
operands BEFORE the result register is chosen -- so an operation's result reuses the FIRST freed register.
That is why `function g(a,b) return (a+1) + f() end` puts the temporary at R2 and `debug.getlocal(2,3)` sees
it there. Wua reproduces that numbering only because the left operand is compiled into the destination
register (item 386), and it must keep excluding OP_CONCAT, which is a RANGE instruction.

`luaG_findlocal` walks the named locals of the frame and then answers from the register window up to
`ci->top`, i.e. PUC really does expose in-flight stack slots to `debug.getlocal` by index -- our item 387.
