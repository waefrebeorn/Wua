# WuBuHIVE (vendored)

`hive memory`, the ~WuBu~ family's memory substrate, copied verbatim from
`git@github.com:waefrebeorn/WuBuHIVE` at `1742a61`. Upstream's own gates are what
vouch for it: on this host `make test` runs 91 hive checks and 5074 pool checks
with 0 failures (Windows/MinGW, gcc).

Only `src/wb_budget.c` is compiled here. A named byte budget is the one module
whose contract Wua actually needs: the arena never reclaims, so the only honest
place to stop a runaway program is a counter it can raise from. `wb_hive` and
`wb_tagheap` reclaim by tag, which requires phase lifetimes Wua's collector does
not have (it marks for `__gc` and frees nothing) -- vendoring them is not a plan
to use them.

Rules for this copy:
- Do not edit. Local changes belong upstream, or in a patch documented here.
- Re-copy, do not merge, when upstream moves.
- Nothing else in the tree may include a `wb_` header except `wb_lv_arena.c`,
  so the substrate stays replaceable.
